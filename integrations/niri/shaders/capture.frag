// Geometry follows the output's lower-left grid, including on rotated
// outputs. The incoming scene is already the fully composited sRGB image.
uniform ivec2 lower_left, dst_size;
uniform int factor;
uniform int unorm;
const int four[4] = int[4](2,3,0,1);
const int sixteen[16] = int[16](10,14,11,15,6,2,7,3,9,13,8,12,5,1,4,0);

vec4 load(ivec2 p) {
    return codes(texelFetch(source, scene(p), 0));
}

void main() {
    ivec2 start = lower_left + min(ivec2(gl_FragCoord.xy), dst_size - 1) * ivec2(factor, -factor);
    int side = factor / 2;
    int n = side * side;
    vec4 sum = vec4(0.);
    for (int k = 0; k < n; ++k) {
        int slot = n == 1 ? 0 : n == 4 ? four[k] : sixteen[k];
        ivec2 p = start + 2 * ivec2(slot % side, -(slot / side));
        vec4 v = load(p) + load(p + ivec2(1,0)) + load(p - ivec2(0,1)) + load(p + ivec2(1,-1));
        sum = rounded(sum + rounded(v * (0.25 / 255.)) / float(n));
    }
    color = unorm != 0 ? rounded(codes(sum) / 255.) : sum;
}
