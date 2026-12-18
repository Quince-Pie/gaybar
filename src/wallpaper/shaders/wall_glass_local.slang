#language slang 2026
module wall_glass_local;
import liquidglass;
import wall_source_decode;

// Vulkan ABI adapter only. Material values come from the extracted host model.
// Keep the current renderer's negative-height viewport convention.
struct Geometry {
    float2 resolution;
    float edrScale;
    uint mode;
    float materialOpacity;
    uint nativeRamp;
    float2 projectionOffset;
    int2 origin;
    uint4 srcMeta;
    float4 auxParams;
}
[[vk::push_constant]] ConstantBuffer<Geometry> geometry;
struct GlassUniforms
{
    SdfFragmentUniforms sdf;
    float4 optics[14];
}
[[vk::binding(0,0)]] ConstantBuffer<GlassUniforms> glass;
[[vk::binding(1,0)]] Texture2D<half4> pyramid;
[[vk::binding(2,0)]] SamplerState pyramidSampler;
[[vk::binding(3,0)]] [[vk::input_attachment_index(0)]] SubpassInput<float4> previousColor;

struct EffectUniforms
{
    SdfFragmentUniforms sdf;
    VibrantColorMatrix<half> matrix;
    SdfKeyFillHighlightParams<half> highlight;
    SdfGradientParams<half> gradient;
    SdfFillParams<half> fill;
    float2 faceCircular;
}
[[vk::binding(4,0)]] ConstantBuffer<EffectUniforms> effect;
[[vk::binding(5,0)]] Texture2D<half4> ramp;
[[vk::binding(6,0)]] SamplerState rampSampler;
[[vk::binding(7,0)]] Texture2D<half4> maskTexture;
[[vk::binding(8,0)]] Texture2D<half4> cachedSdf;
[[vk::binding(9,0)]] StructuredBuffer<uint> srcBuf0;
[[vk::binding(10,0)]] StructuredBuffer<uint> srcBuf1;

struct ExtraUniforms {
    uint4 u0; uint4 u1; uint4 u2; uint4 u3;
    float4 f0; float4 f1; float4 f2; float4 f3;
    float4 f4; float4 f5; float4 f6; float4 f7;
    float4 f8; float4 f9; float4 f10; float4 f11;
}
[[vk::binding(11,0)]] ConstantBuffer<ExtraUniforms> extraUniforms;

struct Vertex
{
    [[vk::location(0)]] float2 position;
    [[vk::location(1)]] float2 local;
    [[vk::location(2)]] float2 sourceUV;
}
struct Varying
{
    float4 position : SV_Position;
    float2 local : TEXCOORD0;
    float2 sourceUV : TEXCOORD1;
}
struct EffectVarying
{
    float4 position : SV_Position;
    noperspective float2 local : TEXCOORD0;
    noperspective float2 sourceUV : TEXCOORD1;
}
[shader("vertex")]
Varying glassVertex(Vertex input)
{
    Varying output;
    precise float2 first = input.position * geometry.resolution;
    output.position = float4(fma(float2(1), geometry.projectionOffset, first), 0, 1);
    output.local = input.local;
    output.sourceUV = input.sourceUV;
    return output;
}
// Original half fragment source and preblend UNORM clamp. The Vulkan
// attachment owns the original ONE / ONE_MINUS_SRC_ALPHA ADD operation.
// Protected widening keeps the final half source boundary observable.
[[vk::constant_id(101)]] const bool attachmentSourceOver=false;
float4 plainBlendSource(half4 source)
{
    source=saturate(source);
    return float4(nativeHalfToFloat(source.x),nativeHalfToFloat(source.y),
        nativeHalfToFloat(source.z),nativeHalfToFloat(source.w));
}
// The same point-space lens, adaptive blur fill, side stroke and shadow
// as the bar. SDF coordinates and the source projection are independent.
// Glass uses the otherwise idle effect SDF block for wm_glass_view.
// A zero-blur capture normally stays in half precision. A fractional
// layer clip first resolves it through a full-size BGRA8 image on Metal.
// Evaluate the four texels of that image at the refracted UV. This keeps
// both filtering steps and the intermediate byte rounding without a
// second output-sized allocation.
float4 resolvedTexel(float2 uv)
{
    uv = clamp(uv,geometry.auxParams.xy,geometry.auxParams.zw);
    return round(float4(pyramid.SampleLevel(pyramidSampler, uv, 0)) * 255.0f);
}

float4 sample_pyramid(float2 uv, float lod)
{
    [branch] if (effect.sdf.tr.w != 0.0f) {
        uint w, h;
        pyramid.GetDimensions(w, h);
        float2 extent = 2.0f * float2(w, h);
        float2 p = uv * extent - 0.5f;
        float2 cell = floor(p);
        float2 phase = round((p - cell) * 256.0f) * (1.0f / 256.0f);
        float2 lo = (cell + 0.5f) / extent, hi = (cell + 1.5f) / extent;
        float4 a = resolvedTexel(lo);
        [branch] if (all(phase == 0.0f))
            return float4(half4(a * (1.0f / 255.0f)));
        float4 b = resolvedTexel(float2(hi.x,lo.y));
        float4 c = resolvedTexel(float2(lo.x,hi.y));
        float4 d = resolvedTexel(hi);
        float4 sample = lerp(lerp(a,b,phase.x),lerp(c,d,phase.x),phase.y);
        return float4(half4(sample * (1.0f / 255.0f)));
    }
    return float4(sampleGlassBackdrop<half,true>(pyramid,pyramidSampler,uv,half(lod)));
}

float near_half(float x) {return roundToHalf(x).toFloat();}

#define mix lerp
#define u_opt glass.optics
#include "lg_optics.inc"
#undef u_opt
#undef mix

float4 shadeGlass<let cached : bool>(Varying input)
{
    let projection = effect.sdf.arg;
    let shadowUV = effect.sdf.tr.xy;
    let presence = geometry.materialOpacity;
    let pixel = effect.sdf.tr.z * presence;
    let edgeStyle = effect.sdf.arg2;
    half4 sdf = half4(10000.0h,0.0h,0.0h,0.0h);
    int mode = int(glass.sdf.arg.z);
    if (cached)
        sdf = sampleCachedSdf<half,true>(cachedSdf,rampSampler,input.local);
    else if (mode >= 0)
        sdf = computeSDFWithMode<half>(input.local,mode,glass.sdf);
    // During materialization the backdrop layer renders to its own
    // tight target. Align the derivative pair with that target even
    // when the composition has been fused into the wallpaper draw.
    uint phase = uint(edgeStyle.w);
    float2 dx = ddx_fine(input.local), dy = ddy_fine(input.local);
    float2 delta = abs(float2(ddx_fine(float(sdf.x)),ddy_fine(float(sdf.x))));
    [branch] if (phase != 0u && sdf.w > 0.0h && abs(float(sdf.x)) <= 2.0f * effect.sdf.tr.z) {
        int2 cell = int2(input.position.xy);
        if ((phase & 1u) != 0u) {
            float2 neighbor = input.local + ((cell.x & 1) != 0 ? dx : -dx);
            half4 other = cached ? sampleCachedSdf<half,true>(cachedSdf,rampSampler,neighbor)
                                 : computeSDFWithMode<half>(neighbor,mode,glass.sdf);
            delta.x = abs(float(other.x)-float(sdf.x));
        }
        if ((phase & 2u) != 0u) {
            float2 neighbor = input.local + ((cell.y & 1) != 0 ? dy : -dy);
            half4 other = cached ? sampleCachedSdf<half,true>(cachedSdf,rampSampler,neighbor)
                                 : computeSDFWithMode<half>(neighbor,mode,glass.sdf);
            delta.y = abs(float(other.x)-float(sdf.x));
        }
    }
    float fw = max(delta.x+delta.y,0.0001f);
    half width = max(half(delta.x) + half(delta.y),half(0.0001f));
    float coverage = float(half(saturate(float(glassDivide(-sdf.x,width))+0.5f))*sdf.w);
    float edge = edge_light(float3(sdf.xyz),fw,coverage,edgeStyle.xy,pixel)*float(sdf.w);
    float2 shadows = float2(0.0f);
    if (glass.optics[3].y > 0.0f || glass.optics[3].x > 0.0f)
    {
        // The drop shadow stays at eight points. The ring moves with
        // materialization. Only a partially covered edge needs both
        // shifted distances, and at rest the two positions coincide.
        float2 offset = coverage == 1.0f ? presence * shadowUV : shadowUV;
        half4 other = cached ? sampleCachedSdf<half,true>(cachedSdf,rampSampler,input.local+offset)
                             : computeSDFWithMode<half>(input.local+offset,abs(mode) | 4,glass.sdf);
        half4 ring = other;
        if (presence < 1.0f && coverage > 0.0f && coverage < 1.0f) {
            float2 pos = input.local + presence * shadowUV;
            ring = cached ? sampleCachedSdf<half,true>(cachedSdf,rampSampler,pos)
                          : computeSDFWithMode<half>(pos,abs(mode) | 4,glass.sdf);
        }
        shadows = glass_shadow(float(other.x),float(ring.x),coverage,1.0f,presence)
                  * float2(other.w,ring.w);
    }
    if (coverage <= 0.0f && edge <= 0.0001f && shadows.x <= 0.0001f)
        discard;
    let grad = float2(sdf.yz);
    let n = float2(dot(grad,projection.xy),dot(grad,projection.zw));
    let color = glass_source(input.sourceUV,n,float(sdf.x),1.0f,coverage,
                             shadows.x,shadows.y,edge,edgeStyle.z,presence);
    half4 source = half4(half3(color.rgb * geometry.edrScale),half(color.a));
    // The animated CABackdropLayer is composited before its sibling tint
    // and highlight. Fuse its intermediate UNORM store into this pass.
    if (presence < 1.0f)
        source = multiplyUnormHalf(unorm8TexelHalf(saturate(source)), unorm8ScalarHalf(presence));
    if (attachmentSourceOver) return plainBlendSource(source);
    return float4(sourceOverHalf(source,half4(previousColor.SubpassLoad())));
}

[shader("fragment")]
float4 regularFragment(Varying input) : SV_Target { return shadeGlass<false>(input); }
[shader("fragment")]
float4 clearFragment(Varying input) : SV_Target { return shadeGlass<false>(input); }
[shader("fragment")]
float4 regularCachedFragment(Varying input) : SV_Target { return shadeGlass<true>(input); }
[shader("fragment")]
float4 clearCachedFragment(Varying input) : SV_Target { return shadeGlass<true>(input); }

half4 diffuseHighlight(half4 sdf)
{
    float4 key = float4(effect.highlight.params[0]);
    float4 diffuse = float4(effect.highlight.params[1]);
    float depth = -float(sdf.x);
    float fw = max(glassFwidth(depth),0.0001f);
    float facing = abs(dot(key.zw,float2(sdf.yz))) / max(length(float2(sdf.yz)),0.0001f);
    float value = light_lobe(depth,fw,key.x,facing,key.y,diffuse.w,0.0f);
    // Binary16 rounds a vanishing diffuse lobe's cosine to one.
    // Its saturated angular weight is zero, even on an aligned normal.
    if (diffuse.y < 1.0f)
        value += light_lobe(depth,fw,diffuse.x,facing,diffuse.y,1.0f,diffuse.z);
    if (value < 0.0001f || depth < -5.0f) discard;
    return half4(half(value) * effect.highlight.color0);
}

[shader("fragment")]
float4 faceFragment(EffectVarying input) : SV_Target
{
    half coverage;
    if (geometry.mode==0) coverage=half(1);
    else if (geometry.mode==10)
    {
        // Native circle_image10: float length/derivatives, final half coverage.
        float radius=m1SqrtF32(fma(input.local.y,input.local.y,
                                  orderedMultiply(input.local.x,input.local.x)));
        coverage=half(saturate((1.0f-radius)/max(glassFwidth(radius),0.0001f)+0.5f));
    }
    else coverage=supercircleCoverage<half>(input.local,effect.faceCircular);
    half4 dst = unorm8TexelHalf(half4(previousColor.SubpassLoad()));
    return float4(vibrantColorMatrixSourceOver<half>(half4(coverage),dst,effect.matrix));
}
[shader("fragment")]
float4 highlightFragment(EffectVarying input) : SV_Target
{
    half4 sdf = sdfElementImage<half>(input.local,SdfElementShape(geometry.mode),effect.sdf);
    half4 highlight = diffuseHighlight(sdf);
    half4 dst = unorm8TexelHalf(half4(previousColor.SubpassLoad()));
    return float4(vibrantColorMatrixSourceOver<half>(highlight,dst,effect.matrix));
}
[shader("fragment")]
float4 highlightCachedFragment(EffectVarying input) : SV_Target
{
    half4 sdf = cachedSdf.SampleLevel(pyramidSampler,input.local,0);
    half4 highlight = diffuseHighlight(sdf);
    return float4(vibrantColorMatrixSourceOver<half>(highlight,
        unorm8TexelHalf(half4(previousColor.SubpassLoad())),effect.matrix));
}
[shader("fragment")]
float4 tintMaskFragment(EffectVarying input) : SV_Target
{
    half4 sdf = sdfElementImage<half>(input.local,SdfElementShape(geometry.mode),effect.sdf);
    return float4(sdfFill<half>(sdf,effect.fill));
}
[shader("fragment")]
float4 tintGradientFragment(EffectVarying input) : SV_Target
{
    half4 sdf = sdfElementImage<half>(input.local,SdfElementShape(geometry.mode),effect.sdf);
    half4 gradient = geometry.nativeRamp!=0 ? sdfGradientHardwareFixedRamp(sdf,ramp,rampSampler,effect.gradient) : sdfGradient<half>(sdf,ramp,rampSampler,effect.gradient);
    return float4(float(gradient.a), 0.0f, 0.0f, 1.0f);
}
[shader("fragment")]
float4 tintApplyMaskFragment(EffectVarying input) : SV_Target
{
    // Native half dest-in, then an RGBA8 group store before final composition.
    if (geometry.mode == 0) return float4(0);
    half alpha = unorm8TexelHalf(pyramid.SampleLevel(pyramidSampler, input.sourceUV, 0)).r;
    return float4(multiplyUnormHalf(unorm8TexelHalf(half4(previousColor.SubpassLoad())),alpha));
}
float safeAddF32(float a, float b)
{
    return spirv_asm {
        OpCapability FloatControls2;
        OpExtension "SPV_KHR_float_controls2";
        %v:$$float = OpFAdd $a $b;
        OpDecorate %v FPFastMathMode 0;
        result:$$float = OpCopyObject %v;
    };
}
float safeSubF32(float a, float b)
{
    return spirv_asm {
        OpCapability FloatControls2;
        OpExtension "SPV_KHR_float_controls2";
        %v:$$float = OpFSub $a $b;
        OpDecorate %v FPFastMathMode 0;
        result:$$float = OpCopyObject %v;
    };
}
float clampCoordF32(float value)
{
    uint bits = asuint(value);
    if ((bits & 0x80000000u) != 0u) return 0.0f;
    return bits >= 0x3f800000u ? 1.0f : value;
}

[shader("fragment")]
float4 tintCompositeFragment(EffectVarying input) : SV_Target
{
    int2 p = int2(input.position.xy);
    half maskAlpha;
    half gradW;
    if (extraUniforms.u1.z != 0u) {
        // Fused quad-parity exact evaluation of tint mask + tint gradient.
        // Evaluate all screen-space derivatives before any discard.
        float2 dLdx = ddx_fine(input.local);
        float2 dLdy = ddy_fine(input.local);
        int2 maskOrigin = asint(extraUniforms.u0.xy);
        int2 grpOrigin = asint(extraUniforms.u0.zw);
        bool sameSdf = extraUniforms.u1.w != 0u;
        bool nat = geometry.nativeRamp != 0u;

        half4 gSdf = sdfElementImage<half>(input.local, SdfElementShape(geometry.mode), effect.sdf);
        float depth = nat
            ? safeSubF32(nativeHalfToFloat(-gSdf.x), effect.gradient.params0.x)
            : ((-gSdf.x).toFloat() - effect.gradient.params0.x);
        float ge = nat
            ? safeAddF32(depth, effect.gradient.params0.z)
            : (depth + effect.gradient.params0.z);
        float gdx = abs(ddx_fine(ge));
        float gdy = abs(ddy_fine(ge));

        if (sameSdf) {
            half md = effect.fill.params0.x + gSdf.x;
            float mnd = (-md).toFloat();
            float mdx = abs(ddx_fine(mnd));
            float mdy = abs(ddy_fine(mnd));

            float mcov;
            if (mnd >= 0.5f) {
                mcov = 1.0f;
            } else if (mnd <= -0.5f) {
                mcov = 0.0f;
            } else {
                if ((maskOrigin.x & 1) != 0) {
                    float sx = (((p.x - maskOrigin.x) & 1) == 0) ? 1.0f : -1.0f;
                    half4 mSdfX = sdfElementImage<half>(input.local + dLdx * sx, SdfElementShape(geometry.mode), effect.sdf);
                    mdx = abs((-(effect.fill.params0.x + mSdfX.x)).toFloat() - mnd);
                }
                if ((maskOrigin.y & 1) != 0) {
                    float sy = (((p.y - maskOrigin.y) & 1) == 0) ? 1.0f : -1.0f;
                    half4 mSdfY = sdfElementImage<half>(input.local + dLdy * sy, SdfElementShape(geometry.mode), effect.sdf);
                    mdy = abs((-(effect.fill.params0.x + mSdfY.x)).toFloat() - mnd);
                }
                float mfw = saturate(max(mdx + mdy, 0.0001f));
                mcov = saturate(mnd / mfw + 0.5f);
            }
            half ma = selectFast(md > 1.0h, 0.0h, gSdf.w * half(mcov)) * effect.fill.color.a;
            maskAlpha = unorm8ScalarHalf(float(ma));

            if (maskAlpha == 0.0h)
                discard;
        } else {
            float2 dMdx = ddx_fine(input.sourceUV);
            float2 dMdy = ddy_fine(input.sourceUV);
            bool isCached = extraUniforms.u1.x != 0u;
            uint maskMode = extraUniforms.u1.y;
            SdfFragmentUniforms maskU;
            maskU.arg = extraUniforms.f0;
            maskU.tr = extraUniforms.f1;
            maskU.arg2 = extraUniforms.f2;
            half4 mSdf = isCached
                ? cachedSdf.SampleLevel(pyramidSampler, input.sourceUV, 0)
                : sdfElementImage<half>(input.sourceUV, SdfElementShape(maskMode), maskU);

            half md = effect.fill.params0.x + mSdf.x;
            float mnd = (-md).toFloat();
            float mdx = abs(ddx_fine(mnd));
            float mdy = abs(ddy_fine(mnd));

            float mcov;
            if (mnd >= 0.5f) {
                mcov = 1.0f;
            } else if (mnd <= -0.5f) {
                mcov = 0.0f;
            } else {
                if ((maskOrigin.x & 1) != 0) {
                    float sx = (((p.x - maskOrigin.x) & 1) == 0) ? 1.0f : -1.0f;
                    float2 mPosX = input.sourceUV + dMdx * sx;
                    half4 mSdfX = isCached
                        ? cachedSdf.SampleLevel(pyramidSampler, mPosX, 0)
                        : sdfElementImage<half>(mPosX, SdfElementShape(maskMode), maskU);
                    mdx = abs((-(effect.fill.params0.x + mSdfX.x)).toFloat() - mnd);
                }
                if ((maskOrigin.y & 1) != 0) {
                    float sy = (((p.y - maskOrigin.y) & 1) == 0) ? 1.0f : -1.0f;
                    float2 mPosY = input.sourceUV + dMdy * sy;
                    half4 mSdfY = isCached
                        ? cachedSdf.SampleLevel(pyramidSampler, mPosY, 0)
                        : sdfElementImage<half>(mPosY, SdfElementShape(maskMode), maskU);
                    mdy = abs((-(effect.fill.params0.x + mSdfY.x)).toFloat() - mnd);
                }
                float mfw = saturate(max(mdx + mdy, 0.0001f));
                mcov = saturate(mnd / mfw + 0.5f);
            }
            half ma = selectFast(md > 1.0h, 0.0h, mSdf.w * half(mcov)) * effect.fill.color.a;
            maskAlpha = unorm8ScalarHalf(float(ma));

            if (maskAlpha == 0.0h)
                discard;
        }

        float gcov;
        if (ge >= 0.5f) {
            gcov = 1.0f;
        } else if (ge <= -0.5f) {
            gcov = 0.0f;
        } else {
            if ((grpOrigin.x & 1) != 0) {
                float sx = (((p.x - grpOrigin.x) & 1) == 0) ? 1.0f : -1.0f;
                half4 gSdfX = sdfElementImage<half>(input.local + dLdx * sx, SdfElementShape(geometry.mode), effect.sdf);
                float dX = nat
                    ? safeSubF32(nativeHalfToFloat(-gSdfX.x), effect.gradient.params0.x)
                    : ((-gSdfX.x).toFloat() - effect.gradient.params0.x);
                float geX = nat ? safeAddF32(dX, effect.gradient.params0.z) : (dX + effect.gradient.params0.z);
                gdx = abs(geX - ge);
            }
            if ((grpOrigin.y & 1) != 0) {
                float sy = (((p.y - grpOrigin.y) & 1) == 0) ? 1.0f : -1.0f;
                half4 gSdfY = sdfElementImage<half>(input.local + dLdy * sy, SdfElementShape(geometry.mode), effect.sdf);
                float dY = nat
                    ? safeSubF32(nativeHalfToFloat(-gSdfY.x), effect.gradient.params0.x)
                    : ((-gSdfY.x).toFloat() - effect.gradient.params0.x);
                float geY = nat ? safeAddF32(dY, effect.gradient.params0.z) : (dY + effect.gradient.params0.z);
                gdy = abs(geY - ge);
            }
            float gfw = saturate(max(gdx + gdy, 0.0001f));
            gcov = saturate(ge / gfw + 0.5f);
        }

        if (gcov == 0.0f || gSdf.w == 0.0h)
            discard;

        if (nat) {
            float coord = orderedMultiply(safeAddF32(depth, effect.gradient.params0.y), effect.gradient.params0.w);
            if ((nativeHalfWord(gSdf.x) & 0x7fffu) > 0x7c00u)
                coord = 1.0f;
            half4 sampled = ramp.SampleLevel(rampSampler, float2(clampCoordF32(coord), 0.5f), 0.0f);
            half valA = roundToHalf(sampled.w.toFloat());
            gradW = (valA * effect.gradient.color.a) * half(gcov * gSdf.w.toFloat());
        } else {
            half4 sampled = ramp.SampleLevel(rampSampler, float2((depth + effect.gradient.params0.y) * effect.gradient.params0.w, 0.5f), 0.0f);
            gradW = (sampled.a * effect.gradient.color.a) * half(gcov * gSdf.w.toFloat());
        }
        if (gradW == 0.0h)
            discard;
    } else {
        int2 maskOrigin = asint(effect.sdf.arg.xy);
        maskAlpha = unorm8TexelHalf(maskTexture.Load(int3(p - maskOrigin, 0))).r;
        if (maskAlpha == 0.0h)
            discard;
        gradW = pyramid.Load(int3(p - geometry.origin, 0)).r;
        if (gradW == 0.0h)
            discard;
    }
    half4 dst = unorm8TexelHalf(half4(previousColor.SubpassLoad()));
    half4 tintRaw = backdropAwareVibrantColorMatrixSourceOver<half>(
        half4(0.0h, 0.0h, 0.0h, gradW), dst, half4(0.0h), effect.matrix);
    half4 tintQ = unorm8TexelHalf(saturate(tintRaw));
    half4 source = unorm8TexelHalf(saturate(multiplyUnormHalf(tintQ, maskAlpha)));
    if (attachmentSourceOver) return plainBlendSource(source);
    return float4(sourceOverHalf(source, dst));
}
[shader("fragment")]
float4 tintBackdropFragment(EffectVarying input) : SV_Target
{
    // Source raw-image copy into the explicit RGBA16F backdrop attachment.
    return float4(unorm8TexelHalf(pyramid.SampleLevel(pyramidSampler, input.sourceUV, 0)));
}

[shader("fragment")]
float4 wallpaperFragment(EffectVarying input) : SV_Target
{
    // Both wallpaper inputs are already sized to the output; exact texel copy.
    // geometry.origin is the output pixel of the bound source's first texel: zero for a
    // whole-image source, the block's corner when the outgoing image is bound by blocks.
    return float4(loadSourcePixel(int2(input.position.xy) - geometry.origin, pyramid, srcBuf0, srcBuf1, geometry.srcMeta));
}

half revealCoverage(float2 p)
{
    // The incoming image is clipped by the moving circle. Core Animation
    // evaluates the normalized circle in float, including its derivatives.
    float r = m1SqrtF32(fma(p.y,p.y,orderedMultiply(p.x,p.x)));
    return half(saturate((1.0f - r) / max(glassFwidth(r), 0.0001f) + 0.5f));
}
[shader("fragment")]
float4 revealFragment(EffectVarying input) : SV_Target
{
    int2 p = int2(input.position.xy);
    half alpha = revealCoverage(input.local);
    if (alpha == 0.0h)
        discard;
    half4 value = loadSourcePixel(p, pyramid, srcBuf0, srcBuf1, geometry.srcMeta);
    half4 source = multiplyUnormHalf(value, alpha);
    if (attachmentSourceOver) return plainBlendSource(source);
    return float4(sourceOverHalf(source, half4(previousColor.SubpassLoad())));
}
