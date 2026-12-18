#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
out vec4 color;
uniform sampler2D source;

// Map top-left output texels to the native orientation of the blit.
uniform ivec2 origin;
uniform ivec4 axes;
ivec2 scene(ivec2 p) {
    return clamp(origin + p.x * axes.xy + p.y * axes.zw, ivec2(0), textureSize(source, 0) - 1);
}

// Round to nearest even explicitly. Some fragment paths convert to
// half toward zero, which shifts high-contrast refracted edges.
vec4 rounded(vec4 q) {
    vec4 m = abs(q);
    vec4 lift = mix(vec4(0.), vec4(0.00006103515625), lessThan(m, vec4(0.00006103515625)));
    uvec4 bits = floatBitsToUint(m + lift);
    uvec4 half_bits = (bits + 0xfffu + ((bits >> 13u) & 1u)) & ~0x1fffu;
    return sign(q) * (uintBitsToFloat(half_bits) - lift);
}
float near_half(float x) {
    return rounded(vec4(x)).x;
}
vec4 codes(vec4 q) {
    return floor(q * 255. + 0.5);
}
vec4 sum_box(vec4 a, vec4 b, vec4 c, vec4 d) {
    return rounded(rounded(rounded(a + b) + c) + d);
}
