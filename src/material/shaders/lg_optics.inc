// Golden Gate, SDR, premultiplied over an opaque sRGB backdrop.
// Included by SkSL, the software rasterizer and the Slang wallpaper
// presenter. The host supplies u_opt (wm_optical_packet), sample_pyramid
// and mix. Distances, their derivatives and displacements share one unit.
// The sampler takes normalized UV and an explicit fractional mip level.

float sat1(float x) {
    return clamp(x, 0.0, 1.0);
}

float2 half_pair(float2 x) {
    return float2(near_half(x.x),near_half(x.y));
}

float bevel_profile(float depth, float inv_height, float amount) {
    float t = depth * inv_height;
    if (t >= 1.0) return 0.0;
    if (t <= 0.0) return amount;
    float x = near_half(t);
    float y = near_half(near_half(2.0 - x) * x);
    float profile = near_half(sqrt(y));
    return near_half(amount - profile * amount);
}

// The M1 texture unit uses a six-bit fractional mip weight. Fixed
// fill and bleed levels are precomputed by wm_glass_pack.
float blur_level(float radius) {
    if (radius <= 0.0) return 0.0;
    float r = near_half(radius);
    if (r < 2.0) r = near_half(r * 0.5 + 1.0);
    return floor(near_half(log2(r)) * 64.0) * 0.015625;
}

float gauss_falloff(float x) {
    float s = sat1(x * 0.25 + 0.5) * 4.0 - 2.0;
    float s2 = s * s;
    return ((((0.002954483 * s2 - 0.034454346) * s2 + 0.16821289) * s2 - 0.56054688) * s + 0.5);
}

float3 apply_cm(float3 rgb, float4 r0, float4 r1, float4 r2) {
    return float3(dot(rgb, r0.xyz) + r0.w,
                  dot(rgb, r1.xyz) + r1.w,
                  dot(rgb, r2.xyz) + r2.w);
}

float light_lobe(float depth, float fw, float height, float facing, float spread,
                 float curvature, float amount) {
    float x = sat1(depth / height);
    float profile = depth < height ? 1.0 - curvature * x : 0.0;
    float mask = sat1(0.5 + depth / fw) * sat1(0.5 + (height - depth) / fw);
    float v = profile * mask * sat1((facing - spread) / (1.0 - spread));
    return v / (1.0 + amount * (1.0 - v));
}

float edge_light(float3 sdf, float fw, float coverage, float2 lighting, float pixel) {
    float spread = lighting.x;
    float2 f = clamp((float2(sdf.y, -sdf.y) - spread) / (1.0 - spread), 0.0, 1.0);
    float profile = sat1(0.5 + (pixel - sdf.x) / fw) * (1.0 - coverage);
    f *= profile;
    f /= 1.0 + lighting.y * (1.0 - f);
    return f.x + f.y;
}

float3 grade_face(float3 rgb) {
    float luma = dot(rgb, float3(0.212646484, 0.715332031, 0.07220459));
    float scale = sat1(1.0 - luma * u_opt[3].w);
    float3 adjusted = mix(float3(luma * scale), rgb * scale, 1.0 + (1.0 - scale) * 0.30004883);
    return apply_cm(adjusted, u_opt[4], u_opt[5], u_opt[6]);
}

float lens_lod(float depth) {
    float d0 = u_opt[11].x;
    float d1 = u_opt[11].y;
    // The last two breakpoints coincide. The Metal saturate of the
    // resulting unordered ramp is zero, so this term contributes nothing.
    float2 w = float2(d0 < d1 ? sat1((depth - d0) / (d1 - d0)) : 0.0,
                      d1 < 0.0 ? sat1(1.0 - depth / d1) : 0.0);
    return blur_level(u_opt[1].y * (u_opt[10].x - dot(w, u_opt[10].yz)));
}

float2 ray_uv(float2 uv, float2 dir, float lift) {
    float2 result = uv + lift * dir;
    // The shader variant with bleed rounds the complete coordinate.
    return u_opt[2].y > 0.0 ? half_pair(result) : result;
}

float3 optical_face(float2 uv, float2 n, float dist, float unit, float presence) {
    float depth = near_half(-dist / unit);
    float2 dir = half_pair(n * unit);
    float inner = bevel_profile(depth, u_opt[0].y, u_opt[0].x);
    float3 rgb = sample_pyramid(ray_uv(uv, dir, inner), lens_lod(inner * unit + dist)).xyz;
    if (u_opt[1].w > 0.0) {
        float2 offset = u_opt[13].zw;
        float3 fill = 0.5 * (sample_pyramid(uv + offset, u_opt[1].w).xyz +
                             sample_pyramid(uv - offset, u_opt[1].w).xyz);
        float3 tinted = rgb + u_opt[11].z * max(fill - rgb, 0.0)
                           + u_opt[11].w * min(fill - rgb, 0.0);
        rgb = mix(tinted, fill, u_opt[12].x);
    }
    float fadeWidth = presence * unit;
    if (u_opt[1].x > 0.0 && dist > -fadeWidth) {
        float outer = bevel_profile(depth, u_opt[0].w, u_opt[0].z);
        float3 outside = sample_pyramid(ray_uv(uv, dir, outer), lens_lod(outer * unit + dist)).xyz;
        rgb = mix(rgb, outside, u_opt[1].x * sat1(1.0 + dist / fadeWidth));
    }
    float3 col = grade_face(rgb);
    if (presence < 1.0) col = mix(rgb, col, presence);
    if (u_opt[2].y > 0.0) {
        float bleed = bevel_profile(depth, u_opt[10].w, u_opt[2].x);
        float3 light = sample_pyramid(ray_uv(uv, dir, bleed), u_opt[1].z).xyz;
        float3 tint = apply_cm(light, u_opt[7], u_opt[8], u_opt[9]);
        float luma = sat1(dot(col, float3(0.212646484, 0.715332031, 0.07220459)));
        float k = mix(luma, 1.0 - luma, u_opt[12].w);
        k = k * k * sat1(1.0 - dist / fadeWidth);
        col = mix(col, tint, k * k * u_opt[2].y);
    }
    return col;
}

float2 glass_shadow(float ds, float ringDistance, float coverage, float unit, float presence) {
    float outer = sat1(gauss_falloff(ds * u_opt[2].w)) * u_opt[3].x;
    float radius = 1.0 + 4.0 * presence;
    float scaled = ringDistance * (0.70703125 / (radius * unit));
    float width = 2.828125 * presence / radius;
    float ring = sat1(gauss_falloff(scaled) - gauss_falloff(scaled + width)) *
                 coverage * u_opt[3].y;
    return float2(outer, ring);
}

float4 glass_source(float2 uv, float2 n, float dist, float unit, float coverage,
                    float shadow, float ring, float edge, float bias, float presence) {
    float4 body = float4(0.0);
    if (coverage > 0.0) {
        body = float4(optical_face(uv, n, dist, unit, presence), 1.0);
    }
    float4 o = mix(float4(0.0, 0.0, 0.0, shadow), body, coverage);
    o = mix(o, float4(0.0, 0.0, 0.0, 1.0), ring);
    if (edge > 0.0001) {
        float3 backdrop = sample_pyramid(uv, 0.0).xyz;
        float3 correction = min(grade_face(backdrop), backdrop);
        float3 rgb = o.xyz + (1.0 - o.w) * mix(backdrop, correction, edge);
        rgb *= 1.0 + (bias * edge) * (3.0 - 2.0 * rgb);
        o.w += (1.0 - o.w) * edge;
        o.xyz = rgb - (1.0 - o.w) * backdrop;
    }
    o.xyz = clamp(o.xyz, float3(-0.75 * o.w), float3(u_opt[3].z * o.w));
    return o;
}
