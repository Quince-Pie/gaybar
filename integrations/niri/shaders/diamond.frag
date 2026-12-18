uniform ivec2 offset;
vec4 tap(int x, int y) {
    return texelFetch(source, ivec2(gl_FragCoord.xy) - offset + ivec2(2 + x, 2 + y), 0);
}

// Half FMA, including exact ties. Compare the unrounded product with
// the half midpoint minus the accumulator, as in panel.c.
vec4 add_tap(vec4 v, float weight, vec4 acc) {
    vec4 product = v * weight;
    vec4 s = product + acc;
    vec4 lift = mix(vec4(0.), vec4(0.00006103515625), lessThan(s, vec4(0.00006103515625)));
    uvec4 lo = floatBitsToUint(s + lift) & ~0x1fffu;
    vec4 split = (uintBitsToFloat(lo | 0x1000u) - lift) - acc;
    uvec4 up = uvec4(greaterThan(product, split)) | (uvec4(equal(product, split)) & (lo >> 13u));
    return uintBitsToFloat(lo + ((up & 1u) << 13u)) - lift;
}
void main() {
    vec4 diag = sum_box(tap(1,-1), tap(-1,-1), tap(-1,1), tap(1,1));
    vec4 axial = sum_box(tap(-1,0), tap(0,-1), tap(1,0), tap(0,1));
    vec4 far4 = sum_box(tap(-2,0), tap(0,-2), tap(2,0), tap(0,2));
    vec4 acc = rounded(tap(0,0) * 0.10546875);
    acc = add_tap(diag, 0.07708740234375, acc);
    acc = add_tap(axial, 0.0902099609375, acc);
    acc = add_tap(far4, 0.05633544921875, acc);
    color = codes(acc) / 255.;
}
