#language slang 2026
module wall_backdrop;

// Read the final encoded composition once, in output texels. Texture loads
// handle the presentation image's BGRA swizzle without filtering or gamma.
struct Crop { uint2 origin; uint2 extent; uint first; uint stride; }
[[vk::push_constant]] ConstantBuffer<Crop> crop;
[[vk::binding(16,0)]] Texture2D<float4> source;
[[vk::binding(35,0)]] RWStructuredBuffer<uint> pixels;

[shader("compute")]
[numthreads(16, 8, 1)]
void wallBackdrop(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= crop.extent))
        return;
    uint4 c = uint4(source.Load(int3(crop.origin + id.xy, 0)) * 255.0 + 0.5);
    pixels[crop.first + id.y * crop.stride + id.x] = c.x | (c.y << 8) | (c.z << 16) | (c.w << 24);
}
