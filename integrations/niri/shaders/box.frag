// The two-pixel apron supplies the outer taps of the next diamond.
// Read either the reduced scene (first pass) or the previous atlas level.
uniform ivec4 src_rect;
uniform ivec2 dst_size;
uniform ivec2 offset;
uniform int mode; // 0 = atlas, 1 = mirror, 2 = clamp
uniform int copy_base;

vec4 base(ivec2 p) {
    if (mode == 1) {
        ivec2 q = abs(p);
        p = min(q, 2 * (src_rect.zw - 1) - q);
    }
    return texelFetch(source, clamp(p, ivec2(0), src_rect.zw - 1) + src_rect.xy, 0);
}

// An odd extent needs the eight-bit phase, with nearest-even division.
int phase(int x, int n, int size) {
    if (size <= 1 || (size & 1) == 0) return 128;
    int num = clamp(x, 0, n - 1) * 256 + 128;
    int q = num / n;
    int twice = 2 * (num - q * n);
    return 128 + q + int(twice > n || (twice == n && (q & 1) != 0));
}

void main() {
    ivec2 xy = ivec2(gl_FragCoord.xy);
    if (copy_base != 0) {
        color = codes(base(xy + offset)) / 255.;
        return;
    }
    xy -= 2;
    ivec2 w = mode != 0 ? ivec2(128) :
        ivec2(phase(xy.x, dst_size.x, src_rect.z), phase(xy.y, dst_size.y, src_rect.w));
    ivec2 p = 2 * xy + offset + (w >> 8);
    vec4 a = base(p), b = base(p + ivec2(1,0));
    vec4 c = base(p + ivec2(0,1)), d = base(p + 1);
    if (mode == 1) {
        color = rounded(sum_box(c, d, b, a) * 0.25);
    } else if (all(equal(w, ivec2(128)))) {
        color = rounded((codes(a) + codes(b) + codes(c) + codes(d)) * (0.25 / 255.));
    } else {
        w &= 255;
        vec4 lo = codes(a) * float(256 - w.x) + codes(b) * float(w.x);
        vec4 hi = codes(c) * float(256 - w.x) + codes(d) * float(w.x);
        color = rounded(floor((lo * float(256 - w.y) + hi * float(w.y) + 2048.) / 4096.) / 4080.);
    }
}
