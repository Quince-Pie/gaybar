#ifndef GAYBAR_GPU_OUTPUT_SIGNAL_H
#define GAYBAR_GPU_OUTPUT_SIGNAL_H
#include "include/core/SkShader.h"
#include "include/effects/SkRuntimeEffect.h"
#include "protocol/color.h"
#include "src/core/SkRuntimeEffectPriv.h"
#include <cstdio>
#include <string>
#include <vulkan/vulkan.h>
/* Raw child samples already contain associated linear light in the
 * selected primaries. Encode straight RGB, then associate electrical
 * values for the Wayland buffer. Final explicit rounding makes the
 * stored code independent of attachment-store rounding direction. */
template <gb_color_encoding Encoding, int Bits> static sk_sp<SkRuntimeEffect> signal_effect()
{
    static const auto effect = [] {
        std::string source = R"(#version 300
            uniform shader image;
            float halfCode(float x) {
                if(abs(x)<0.00006103515625) return roundEven(x*16777216.0)/16777216.0;
                uint b=floatBitsToUint(x);
                b+=4095u+((b>>13)&1u);
                return uintBitsToFloat(b & 0xffffe000u);
            }
            float srgb(float x) {
                return x<=0.0031308 ? 12.92*x : 1.055*pow(x,1.0/2.4)-0.055;
            }
            float pq(float x) {
                if(x<=0.0) return 0.0;
                float p=pow(min(x*(203.0/10000.0),1.0),2610.0/16384.0);
                float ratio=1.0+((-672.0/4096.0)+(21.0/128.0)*p)/(1.0+(2392.0/128.0)*p);
                return pow(ratio,2523.0/32.0);
            }
            half4 main(float2 xy) {
                float4 v=float4(image.eval(xy));
                if(v.a<=0.0) return half4(0);
        )";
        if constexpr (Encoding == GB_COLOR_SCRGB)
            source += "v.rgb *= 203.0/80.0;";
        else if constexpr (Encoding == GB_COLOR_BT2100)
            source += R"(
            float3 u=v.rgb/v.a;
            v.rgb=float3(pq(u.r),pq(u.g),pq(u.b))*v.a;)";
        else
            source += R"(
            float3 u=clamp(v.rgb/v.a,0.0,1.0);
            v.rgb=float3(srgb(u.r),srgb(u.g),srgb(u.b))*v.a;)";
        if constexpr (Bits == 0)
            source += "return half4(halfCode(v.r),halfCode(v.g),halfCode(v.b),halfCode(v.a));}";
        else if constexpr (Bits == 16)
            source += "return half4(roundEven(clamp(v,0.0,1.0)*65535.0)/65535.0);}";
        else
            source += "return half4(roundEven(clamp(v.rgb,0.0,1.0)*1023.0)/1023.0,1.0);}";
        auto result = SkRuntimeEffect::MakeForShader(SkString(source.c_str()),
                                                     SkRuntimeEffectPriv::ES3Options());
        if (!result.effect)
            std::fprintf(stderr, "gaybar: output color program: %s\n", result.errorText.c_str());
        return result.effect;
    }();
    return effect;
}
template <gb_color_encoding Encoding> static sk_sp<SkRuntimeEffect> storage_effect(VkFormat format)
{
    if (format == VK_FORMAT_R16G16B16A16_SFLOAT)
        return signal_effect<Encoding, 0>();
    if (format == VK_FORMAT_R16G16B16A16_UNORM)
        return signal_effect<Encoding, 16>();
    return signal_effect<Encoding, 10>();
}
static sk_sp<SkRuntimeEffect> presentation_effect(gb_color_encoding encoding, VkFormat format)
{
    if (encoding == GB_COLOR_SCRGB)
        return signal_effect<GB_COLOR_SCRGB, 0>();
    if (encoding == GB_COLOR_BT2100)
        return storage_effect<GB_COLOR_BT2100>(format);
    return storage_effect<GB_COLOR_SRGB>(format);
}
#endif
