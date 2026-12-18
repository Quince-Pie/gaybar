#language slang 2026

/// Blur-pyramid entry points with QuartzCore's binding layout. One compile per kernel:
///   -DLG_KERNEL=1   base-mip copy + first blurred level (variable_blur_copy_base_mip_compute)
///   -DLG_KERNEL=2   one blurred level from the previous one (variable_blur_downsample_compute): the kernel
///                   QuartzCore binds on GPUs that support MTLGPUFamilyApple9, dispatched with 16x32 threads
///                   (-DLG_TG_H=16 for 16x16)
///   -DLG_KERNEL=4   the same, as variable_blur_downsample_compute_agx2 (16x16 threads per 16x32 tile): the
///                   kernel QuartzCore binds when MTLGPUFamilyApple9 is not supported (the M1 Max)
///   (new_metal_context @0x18a832ea4 sets MetalContext+0xe35 bit 0x40 = supportsFamily(MTLGPUFamilyApple9);
///    create_variable_blur_mip_surface 0x18a81fa5c..68 picks ComputeShaderType 6 (non-agx2) or 7 (agx2) from it)
///   -DLG_KERNEL=3   backdrop capture (downsample_blur_vert + downsample_4_frag), with -DLG_HALF=1|0; -DLG_TAPS=6|8
///                   selects downsample_6_frag / downsample_8_frag (texture functions 28 / 29) instead of 4 (27)
/// Compute outputs are single-mip views of the pyramid texture (QuartzCore writes the level through
/// an imageblock slice instead); texture(0) is the input, texture(1)/(2) the output views, buffer(0)
/// the uniforms, sampler(0) linear filtering / nearest mip / clamp to edge.
module lg_metal_blur;

import liquidglass;
#ifndef LG_NATIVE_UNORM8_INPUT
#define LG_NATIVE_UNORM8_INPUT 0
#endif

#if defined(LG_PORTABLE_BOX) && LG_PORTABLE_BOX

#if LG_KERNEL == 2 || LG_KERNEL == 4
[[vk::binding(0, 0)]] Texture2D<float4> textureIn : register(t0);
[[vk::binding(49, 0)]] [vk::image_format("rgba8")] WTexture2D<half4> textureOut : register(u1);
[[vk::push_constant]] ConstantBuffer<PortableBlurDownsampleUniforms> u;

half4 box(int2 index)
{
    let src = uint2(u.src_w, u.src_h);
    let last = int2(src) - 1;
    let odd = ((src & 1u) != 0u) && (src > 1u);
    var phase = uint2(128);
    if (any(odd))
    {
        let dst = uint2(u.dst_w, u.dst_h);
        let i = uint2(clamp(index, int2(0), int2(dst) - 1));
        let numerator = i * 256u + 128u;
        let base = numerator / dst;
        let twiceRemainder = 2u * (numerator - base * dst);
        let up = uint2(twiceRemainder > dst) | (uint2(twiceRemainder == dst) & base & 1u);
        phase += select(odd, base + up, uint2(0));
    }
    let origin = index * 2 + int2(phase >> 8);
    let lo = clamp(origin, int2(0), last);
    let hi = clamp(origin + 1, int2(0), last);
    let a = textureIn.Load(int3(lo, 0));
    let b = textureIn.Load(int3(hi.x, lo.y, 0));
    let c = textureIn.Load(int3(lo.x, hi.y, 0));
    let d = textureIn.Load(int3(hi, 0));
    if (!any(odd))
        return blurSampleHalf(((a + b) + (c + d)) * 0.25f);
    let w = phase & 255u;
    let top = uint4(a * 255.0f + 0.5f) * (256u - w.x) + uint4(b * 255.0f + 0.5f) * w.x;
    let bottom = uint4(c * 255.0f + 0.5f) * (256u - w.x) + uint4(d * 255.0f + 0.5f) * w.x;
    let code = (top * (256u - w.y) + bottom * w.y + 2048u) >> 12;
    return blurSampleHalf(float4(code) / 4080.0f);
}
#endif

#if LG_KERNEL == 1
[[vk::binding(0, 0)]] Texture2D<float4> textureIn : register(t0);
[[vk::binding(49, 0)]] [vk::image_format("rgba8")] WTexture2D<half4> baseOut : register(u1);
[[vk::binding(50, 0)]] [vk::image_format("rgba8")] WTexture2D<half4> blurOut : register(u2);
[[vk::push_constant]] ConstantBuffer<BlurCopyBaseMipUniforms> u;
groupshared half4 boxes[20 * 21];

void fillBaseBox(uint idx, uint2 tg, uint2 extent, int2 lo, int2 hi)
{
    let bx = int(idx % 20u);
    let by = int(idx / 20u);
    let p = int2(bx, by) * 2 - 4;
    let src = p + int2(tg) * 32 + int2(u.tex_coord_base);
    let a = blurSampleHalf(textureIn.Load(int3(clamp(src, lo, hi), 0)));
    let b = blurSampleHalf(textureIn.Load(int3(clamp(src + int2(1, 0), lo, hi), 0)));
    let c = blurSampleHalf(textureIn.Load(int3(clamp(src + int2(0, 1), lo, hi), 0)));
    let d = blurSampleHalf(textureIn.Load(int3(clamp(src + int2(1, 1), lo, hi), 0)));
    boxes[uint(by) * 21u + uint(bx)] = box2x2(a, b, c, d);
    if (!u.no_base_mip && uint(p.x) < extent.x && uint(p.y) < extent.y)
    {
        let o = int2(tg) * 32 + p;
        baseOut.Store(uint2(o), a);
        baseOut.Store(uint2(o + int2(1, 0)), b);
        baseOut.Store(uint2(o + int2(0, 1)), c);
        baseOut.Store(uint2(o + int2(1, 1)), d);
    }
}

[shader("compute")]
[numthreads(16, 16, 1)]
void lg_blur_copy_base_mip(uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tid = tid3.xy;
    let flat = tid.y * 16u + tid.x;
    let lo = int2(u.tex_coord_clamp.xy);
    let hi = int2(u.tex_coord_clamp.zw);
    let extent = min(uint2(32), uint2(u.dst_0_size) - tg3.xy * 32u);
    fillBaseBox(flat, tg3.xy, extent, lo, hi);
    if (flat + 256u < 400u)
        fillBaseBox(flat + 256u, tg3.xy, extent, lo, hi);
    GroupMemoryBarrierWithGroupSync();
    let half_extent = extent >> 1;
    if (u.dst_1_level != 0xffff && tid.x < half_extent.x && tid.y < half_extent.y)
    {
        let i = tid.y * 21u + tid.x;
        let v = diamond13(boxes[i + 44u], boxes[i + 43u], boxes[i + 23u], boxes[i + 45u], boxes[i + 65u],
                          boxes[i + 22u], boxes[i + 24u], boxes[i + 64u], boxes[i + 66u],
                          boxes[i + 42u], boxes[i + 2u],  boxes[i + 46u], boxes[i + 86u]);
        blurOut.Store(tg3.xy * 16u + tid, v);
    }
}
#elif LG_KERNEL == 4
groupshared half4 cache[36 * 21];
half4 diamondAt(uint i)
{
    return diamond13Unflushed(cache[i + 44u], cache[i + 43u], cache[i + 23u], cache[i + 45u], cache[i + 65u],
                              cache[i + 22u], cache[i + 24u], cache[i + 64u], cache[i + 66u],
                              cache[i + 42u], cache[i + 2u],  cache[i + 46u], cache[i + 86u]);
}
[shader("compute")]
[numthreads(16, 32, 1)]
void lg_blur_downsample_agx2(uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tid = tid3.xy;
    let dst = uint2(u.dst_w, u.dst_h);
    let origin = tg3.xy * uint2(16u, 32u);
    let size = min(uint2(16u, 32u), dst - origin);
    let full = size.x == 16u && size.y == 32u;
    let lim = size + 4u;
    let e = (tid.y * 16u + tid.x) * 2u;
    if (e < 720u)
    {
        let row = e / 20u;
        let col = e % 20u;
        let colOk = full || col < lim.x;
        if (colOk && (full || row < lim.y))
        {
            let cell = int2(uint2(col, row) + origin) - 2;
            let slot = row * 21u + col;
            cache[slot] = box(cell);
            cache[slot + 1u] = box(cell + int2(1, 0));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    let p = origin + tid;
    if (full || (p.x < dst.x && p.y < dst.y))
        textureOut.Store(p, diamondAt(tid.y * 21u + tid.x));
}
#elif LG_KERNEL == 3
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
[[vk::push_constant]] ConstantBuffer<GlassDrawPush> push;
struct CaptureVaryings
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
}
[[vk::binding(3, 0)]] Texture2D<vector<Pixel, 4>> texture0 : register(t3);
[[vk::binding(32, 0)]] SamplerState sampler0 : register(s0);
[[vk::binding(17, 0)]] ConstantBuffer<DownsampleBlurUniforms<Pixel>> u : register(b1);

[shader("fragment")]
vector<Pixel, 4> capture_frag(CaptureVaryings i) : SV_Target
{
#if defined(LG_TAPS) && LG_TAPS == 8
    return downsample8<Pixel>(texture0, sampler0, i.uv, u, push.edr_scale, push.aux);
#elif defined(LG_TAPS) && LG_TAPS == 6
    return downsample6<Pixel>(texture0, sampler0, i.uv, u, push.edr_scale, push.aux);
#else
    return downsample4<Pixel>(texture0, sampler0, i.uv, u, push.edr_scale, push.aux);
#endif
}
#endif

#else


// Vulkan transport ABI widens narrow host integers; the original kernels
// perform their addressing in 32-bit integers. Host constructors retain the
// native signed16 base/clamp and unsigned16 destination ranges; renderer limits
// come from actual device image, framebuffer and viewport capabilities.
struct VulkanBlurCopyBaseMipUniforms {
 int2 tex_coord_base; int mirror; int reserved; int4 tex_coord_clamp;
 uint2 dst_0_size; uint2 dst_1_size; uint dst_1_level; uint no_base_mip;
}
// Mode 2 in variable_blur_copy_base_mip_compute. A single reflection
// at each end precedes the clamp, even for very small capture extents.
int2 baseCoordinate(int2 coord, int2 lo, int2 hi, int mirror)
{
    if (mirror != 0)
    {
        coord = max(coord, 2 * lo - coord);
        coord = min(coord, 2 * hi - coord);
    }
    return clamp(coord, lo, hi);
}

// In the tiled copy QuartzCore 1223 adds the lower pair first.
// An odd extent uses a raster copy into RGBA8 followed by a filtered
// 2x2 sample. Preserve that rounding step in the combined dispatch.
half4 baseBox(half4 a, half4 b, half4 c, half4 d, int mirror)
{
    if (mirror != 0)
        return box2x2(d, c, b, a);
    float4 sum = floor(float4(a)*255.0f+0.5f) + floor(float4(b)*255.0f+0.5f)
               + floor(float4(c)*255.0f+0.5f) + floor(float4(d)*255.0f+0.5f);
    // Each nonzero value is normal. Round its binary32 significand
    // before narrowing so this pass only requires ShaderFloat16.
    uint4 bits = asuint(sum * (0.25f / 255.0f));
    bits = (bits + 0xfffu + ((bits >> 13) & 1u)) & ~0x1fffu;
    return half4(asfloat(bits));
}

struct VulkanBlurDownsampleUniforms {
 uint src_level; uint dst_level; uint dst_w; uint dst_h;
 float dst_dx; float dst_dy;
}

#if LG_KERNEL == 1

Texture2D<half4> textureIn : register(t0);
[[vk::image_format("rgba8")]] WTexture2D<half4> baseOut : register(u1);
[[vk::image_format("rgba8")]] WTexture2D<half4> blurOut : register(u2);
[[vk::push_constant]] ConstantBuffer<VulkanBlurCopyBaseMipUniforms> u;
groupshared half4 boxes[20 * 21];
half4 readBlurInput(int2 coordinate)
{
    half4 value=textureIn.Load(int3(coordinate,0));
#if LG_NATIVE_UNORM8_INPUT
    return unorm8TexelHalf(value);
#else
    return value;
#endif
}

void fillBaseBox(uint idx, uint2 tg, uint2 extent, int2 lo, int2 hi)
{
    let bx = int(idx % 20u);
    let by = int(idx / 20u);
    let p = int2(bx, by) * 2 - 4;
    let src = p + int2(tg) * 32 + int2(u.tex_coord_base);
    let a = readBlurInput(baseCoordinate(src, lo, hi, u.mirror));
    let b = readBlurInput(baseCoordinate(src + int2(1, 0), lo, hi, u.mirror));
    let c = readBlurInput(baseCoordinate(src + int2(0, 1), lo, hi, u.mirror));
    let d = readBlurInput(baseCoordinate(src + int2(1, 1), lo, hi, u.mirror));
    boxes[uint(by) * 21u + uint(bx)] = baseBox(a, b, c, d, u.mirror);

    if (u.no_base_mip == 0u && uint(p.x) < extent.x && uint(p.y) < extent.y)
    {
        let o = int2(tg) * 32 + p;
        baseOut.Store(uint2(o), a);
        baseOut.Store(uint2(o + int2(1, 0)), b);
        baseOut.Store(uint2(o + int2(0, 1)), c);
        baseOut.Store(uint2(o + int2(1, 1)), d);
    }
}

/// Each 16x16 group (256 threads = 4 Wave64s / 8 Wave32s, 0 idle lanes) covers a 32x32 tile of
/// mip 0 plus a 4-texel apron (20x20 2x2 boxes in conflict-free 21-stride LDS) and writes 16x16.
[shader("compute")]
[numthreads(16, 16, 1)]
void lg_blur_copy_base_mip(uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tid = tid3.xy;
    let flat = tid.y * 16u + tid.x;
    let lo = int2(u.tex_coord_clamp.xy);
    let hi = int2(u.tex_coord_clamp.zw);
    let extent = min(uint2(32), uint2(u.dst_0_size) - tg3.xy * 32u);

    fillBaseBox(flat, tg3.xy, extent, lo, hi);
    if (flat + 256u < 400u)
        fillBaseBox(flat + 256u, tg3.xy, extent, lo, hi);

    GroupMemoryBarrierWithGroupSync();

    let half_extent = extent >> 1;
    if (tid.x < half_extent.x && tid.y < half_extent.y)
    {
        let i = tid.y * 21u + tid.x;
        let v = diamond13(boxes[i + 44u], boxes[i + 43u], boxes[i + 23u], boxes[i + 45u], boxes[i + 65u],
                          boxes[i + 22u], boxes[i + 24u], boxes[i + 64u], boxes[i + 66u],
                          boxes[i + 42u], boxes[i + 2u],  boxes[i + 46u], boxes[i + 86u]);
        blurOut.Store(tg3.xy * 16u + tid, v);
    }
}

#elif LG_KERNEL == 2

[[vk::image_format("rgba8")]] Texture2D<half4> textureIn : register(t0);
[[vk::image_format("rgba8")]] WTexture2D<half4> textureOut : register(u1);
SamplerState boxSampler : register(s0);
ConstantBuffer<VulkanBlurDownsampleUniforms> u : register(b0);
groupshared half4 boxes[720];

half4 box(float2 uv)
{
    #if LG_NATIVE_UNORM8_INPUT
    return sampleGlassBackdrop<half,true>(textureIn,boxSampler,uv,half(u.src_level));
#else
    return textureIn.SampleLevel(boxSampler,uv,float(u.src_level));
#endif
}

// variable_blur_downsample_compute reads its tile size from threads_per_threadgroup. QuartzCore binds it only on
// GPUs that support MTLGPUFamilyApple9, and dispatches it there with 16x32 threads per group
// (create_variable_blur_mip_surface 0x18a81faf4..b00). -DLG_TG_H=16 gives the 16x16 variant used by the
// earlier differential tests.
#ifndef LG_TG_H
#define LG_TG_H 32
#endif

/// Each 16xLG_TG_H group writes a 16xLG_TG_H tile of level dst_level. A 2x2 box of the source level is one
/// bilinear sample at the corner of four source texels (the centre of a destination texel).
[shader("compute")]
[numthreads(16, LG_TG_H, 1)]
void lg_blur_downsample(uint3 gid3 : SV_DispatchThreadID, uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tgSize = uint2(16, LG_TG_H);
    let dst = uint2(u.dst_w, u.dst_h);
    let origin = tg3.xy * tgSize;
    let tile = min(tgSize, dst - origin);
    let d = float2(u.dst_dx, u.dst_dy);
    half4 v = half4(0.0h);
    let inside = gid3.x < dst.x && gid3.y < dst.y;
    if (tile.x == 1 && tile.y == 1)
    {
        let c = d * (float2(gid3.xy) + 0.5f);
        v = diamond13Single(box(c), box(c + float2(-d.x, 0.0f)), box(c + float2(0.0f, -d.y)), box(c + float2(d.x, 0.0f)), box(c + float2(0.0f, d.y)),
                            box(c + float2(-d.x, -d.y)), box(c + float2(d.x, -d.y)), box(c + float2(-d.x, d.y)), box(c + d),
                            box(c + float2(d.x * -2.0f, 0.0f)), box(c + float2(0.0f, d.y * -2.0f)), box(c + float2(d.x * 2.0f, 0.0f)), box(c + float2(0.0f, d.y * 2.0f)));
    }
    else
    {
        let stride = tile.x + 4;
        let t2 = tid3.xy * 2;
        if (t2.x < tile.x + 4 && t2.y < tile.y + 4)
        {
            let uv = d * (float2(origin + t2) + -1.5f);
            let uvx = uv + float2(d.x, 0.0f);
            let i = stride * t2.y + t2.x;
            boxes[i] = box(uv);
            boxes[i + 1] = box(uvx);
            boxes[i + stride] = box(uv + float2(0.0f, d.y));
            boxes[i + stride + 1] = box(uvx + float2(0.0f, d.y));
        }
        GroupMemoryBarrierWithGroupSync();
        if (inside)
        {
            let r0 = stride * tid3.y + tid3.x;
            let r1 = r0 + stride;
            let r2 = r1 + stride;
            let r3 = r2 + stride;
            let r4 = r3 + stride;
            v = diamond13(boxes[r2 + 2], boxes[r2 + 1], boxes[r1 + 2], boxes[r2 + 3], boxes[r3 + 2],
                          boxes[r1 + 1], boxes[r1 + 3], boxes[r3 + 1], boxes[r3 + 3],
                          boxes[r2], boxes[r0 + 2], boxes[r2 + 4], boxes[r4 + 2]);
        }
    }
    if (inside)
        textureOut.Store(gid3.xy, v);
}

#elif LG_KERNEL == 4

// Single-barrier 16x32 workgroup (512 threads = 8 Wave64s / 16 Wave32s) computing the exact
// AGX2 diamond13Unflushed tile ((w+15)>>4, (h+31)>>5) with conflict-free 21-stride LDS and
// bit-identical IEEE-754 UV rounding for both top (rows 0..19) and bottom (rows 20..35) phases.
[[vk::image_format("rgba8")]] Texture2D<half4> textureIn : register(t0);
[[vk::image_format("rgba8")]] WTexture2D<half4> textureOut : register(u1);
SamplerState boxSampler : register(s0);        // linear filtering, nearest mip, clamp to edge (0x7bff0000082a49)
[[vk::push_constant]] ConstantBuffer<VulkanBlurDownsampleUniforms> u;
groupshared half4 cache[36 * 21];

half4 boxAt(float2 uv)
{
    #if LG_NATIVE_UNORM8_INPUT
    return sampleGlassBackdrop<half,true>(textureIn,boxSampler,uv,half(u.src_level));
#else
    return textureIn.SampleLevel(boxSampler,uv,float(u.src_level));
#endif
}

half4 diamondAt(uint i)
{
    return diamond13Unflushed(cache[i + 44u], cache[i + 43u], cache[i + 23u], cache[i + 45u], cache[i + 65u],
                              cache[i + 22u], cache[i + 24u], cache[i + 64u], cache[i + 66u],
                              cache[i + 42u], cache[i + 2u],  cache[i + 46u], cache[i + 86u]);
}

[shader("compute")]
[numthreads(16, 32, 1)]
void lg_blur_downsample_agx2(uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tid = tid3.xy;
    let dst = uint2(u.dst_w, u.dst_h);
    let origin = tg3.xy * uint2(16u, 32u);
    let size = min(uint2(16u, 32u), dst - origin);
    let full = size.x == 16u && size.y == 32u;
    let lim = size + 4u;
    let flat = tid.y * 16u + tid.x;
    let e = flat * 2u;
    if (e < 720u)
    {
        let d = float2(u.dst_dx, u.dst_dy);
        let row = e / 20u;
        let col = e % 20u;
        let colOk = full || col < lim.x;
        if (colOk && (full || row < lim.y))
        {
            let baseRow = e < 400u ? row : (row - 20u);
            let uv = d * (float2(uint2(col, baseRow) + origin) + -1.5f);
            let slot = row * 21u + col;
            if (e < 400u)
            {
                cache[slot] = boxAt(uv);
                cache[slot + 1u] = boxAt(uv + float2(d.x, 0.0f));
            }
            else
            {
                let dy20 = d.y * 20.0f;
                cache[slot] = boxAt(uv + float2(0.0f, dy20));
                cache[slot + 1u] = boxAt(uv + float2(d.x, dy20));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    let p = origin + tid;
    if (full || (p.x < dst.x && p.y < dst.y))
        textureOut.Store(p, diamondAt(tid.y * 21u + tid.x));
}

#elif LG_KERNEL == 3

#if LG_HALF
typealias Pixel = half;
#else
typealias Pixel = float;
#endif

struct CaptureVaryings
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
}

#if LG_VERT
struct Mvp { float4 c0; float4 c1; float4 c2; float4 c3; }
struct CaptureVertexIn
{
    [vk::location(0)] float4 position;
    [vk::location(1)] float2 uv;
}
ConstantBuffer<Mvp> mvp_matrix : register(b2);
ConstantBuffer<float4> texture_matrix : register(b3);

[shader("vertex")]
CaptureVaryings capture_vert(CaptureVertexIn v)
{
    CaptureVaryings o;
    o.position = mvp_matrix.c3 * v.position.w + (mvp_matrix.c2 * v.position.z + (mvp_matrix.c1 * v.position.y + mvp_matrix.c0 * v.position.x));
    o.uv = texture_matrix.xy * v.uv + texture_matrix.zw;
    return o;
}
#else
Texture2D<vector<Pixel, 4>> texture0 : register(t3);
SamplerState sampler0 : register(s0);
ConstantBuffer<DownsampleBlurUniforms<Pixel>> u : register(b1);
ConstantBuffer<Pixel> edr_scale : register(b6);

[shader("fragment")]
vector<Pixel, 4> capture_frag(CaptureVaryings i) : SV_Target
{
#if defined(LG_TAPS) && LG_TAPS == 8
    return downsample8<Pixel>(texture0, sampler0, i.uv, u, edr_scale);
#elif defined(LG_TAPS) && LG_TAPS == 6
    return downsample6<Pixel>(texture0, sampler0, i.uv, u, edr_scale);
#else
    return downsample4<Pixel>(texture0, sampler0, i.uv, u, edr_scale);
#endif
}
#endif

#elif LG_KERNEL == 5

struct FusedCaptureQuad {
    float4 pos;
    float4 uv;
};

struct FusedCaptureUniforms {
    DownsampleBlurUniforms<half> filter;
    float4 texMat;
    int4 surfaceExtent;
    uint4 counts;
    FusedCaptureQuad quads[9];
};

ConstantBuffer<FusedCaptureUniforms> cap : register(b0);
Texture2D<half4> sceneIn : register(t0);
[[vk::image_format("rgba8")]] WTexture2D<half4> baseOut : register(u1);
[[vk::image_format("rgba8")]] WTexture2D<half4> blurOut : register(u2);
SamplerState linSampler : register(s0);
[[vk::push_constant]] ConstantBuffer<VulkanBlurCopyBaseMipUniforms> u;
groupshared half4 boxes[20 * 21];

half4 readBlurInput(int2 coord)
{
    if (coord.x < 0 || coord.y < 0 || uint(coord.x) >= uint(cap.surfaceExtent.z) ||
        uint(coord.y) >= uint(cap.surfaceExtent.w))
        return half4(0.0h);
    float2 sp = float2(coord + cap.surfaceExtent.xy) + 0.5f;
    uint hit = 99u;
    if (cap.counts.y > 0u) {
        float4 qp0 = cap.quads[0].pos;
        if (sp.x >= qp0.x && sp.x < qp0.z && sp.y >= qp0.y && sp.y < qp0.w) {
            hit = 0u;
        } else {
            for (uint q = 1u; q < cap.counts.y; ++q) {
                float4 qp = cap.quads[q].pos;
                if (sp.x >= qp.x && sp.x < qp.z && sp.y >= qp.y && sp.y < qp.w) {
                    hit = q;
                    break;
                }
            }
        }
    }
    if (hit == 99u)
        return half4(0.0h);
    float4 qp = cap.quads[hit].pos;
    float4 quv = cap.quads[hit].uv;
    float2 uv_raw = lerp(quv.xy, quv.zw, (sp - qp.xy) / (qp.zw - qp.xy));
    float2 uv = cap.texMat.xy * uv_raw + cap.texMat.zw;
    half4 val;
    if (cap.counts.x == 0u)
        val = sampleGlassBackdrop<half,true>(sceneIn, linSampler, uv, half(0));
    else if (cap.counts.x == 4u)
        val = downsample4<half,true>(sceneIn, linSampler, uv, cap.filter, half(1));
    else if (cap.counts.x == 6u)
        val = downsample6<half,true>(sceneIn, linSampler, uv, cap.filter, half(1));
    else
        val = downsample8<half,true>(sceneIn, linSampler, uv, cap.filter, half(1));
    return cap.counts.z != 0u ? unorm8TexelHalf(saturate(val)) : val;
}

void fillBaseBox(uint idx, uint2 tg, uint2 extent, int2 lo, int2 hi)
{
    let bx = int(idx % 20u);
    let by = int(idx / 20u);
    let p = int2(bx, by) * 2 - 4;
    let src = p + int2(tg) * 32 + int2(u.tex_coord_base);
    let a = readBlurInput(baseCoordinate(src, lo, hi, u.mirror));
    let b = readBlurInput(baseCoordinate(src + int2(1, 0), lo, hi, u.mirror));
    let c = readBlurInput(baseCoordinate(src + int2(0, 1), lo, hi, u.mirror));
    let d = readBlurInput(baseCoordinate(src + int2(1, 1), lo, hi, u.mirror));
    boxes[uint(by) * 21u + uint(bx)] = baseBox(a, b, c, d, u.mirror);

    if (u.no_base_mip == 0u && uint(p.x) < extent.x && uint(p.y) < extent.y)
    {
        let o = int2(tg) * 32 + p;
        baseOut.Store(uint2(o), a);
        baseOut.Store(uint2(o + int2(1, 0)), b);
        baseOut.Store(uint2(o + int2(0, 1)), c);
        baseOut.Store(uint2(o + int2(1, 1)), d);
    }
}

[shader("compute")]
[numthreads(16, 16, 1)]
void lg_blur_fused_capture_base_mip(uint3 tid3 : SV_GroupThreadID, uint3 tg3 : SV_GroupID)
{
    let tid = tid3.xy;
    let flat = tid.y * 16u + tid.x;
    let lo = int2(u.tex_coord_clamp.xy);
    let hi = int2(u.tex_coord_clamp.zw);
    let extent = min(uint2(32), uint2(u.dst_0_size) - tg3.xy * 32u);

    fillBaseBox(flat, tg3.xy, extent, lo, hi);
    if (flat + 256u < 400u)
        fillBaseBox(flat + 256u, tg3.xy, extent, lo, hi);

    GroupMemoryBarrierWithGroupSync();

    let half_extent = extent >> 1;
    if (tid.x < half_extent.x && tid.y < half_extent.y)
    {
        let i = tid.y * 21u + tid.x;
        let v = diamond13(boxes[i + 44u], boxes[i + 43u], boxes[i + 23u], boxes[i + 45u], boxes[i + 65u],
                          boxes[i + 22u], boxes[i + 24u], boxes[i + 64u], boxes[i + 66u],
                          boxes[i + 42u], boxes[i + 2u],  boxes[i + 46u], boxes[i + 86u]);
        blurOut.Store(tg3.xy * 16u + tid, v);
    }
}

#endif
#endif
