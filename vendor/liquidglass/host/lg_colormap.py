"""CASDFGradientEffect colour ramp (extracted by the tint-anim teammate, work/agents/tint/tinted/tools/colormap.py;
validated on 22 captured ramps of 11 gradient cases, see validate_host.validate_tint_captures): CA::Render::Gradient::create_color_map(CGColorSpace*, bool half) const
@0x18a843b50, fed by -[CASDFGradientEffect configureLayer:transaction:] @0x18a9000f4 (InterpolatedFunction ctor
@0x18a8430ec, Gradient::set_colors @0x18a6a0c64, InterpolatedFunction::set_locations @0x18a6b6764,
set_interpolations @0x18a843290), timing functions evaluated by CA::Render::TimingFunction::evaluate @0x18a60227c.

Every step is float32 unless noted, in the machine code's operation order (fused multiply-adds where the code
uses fmadd/fmla/fnmsub). Listings: agents/tint/anim/dis_create_color_map.s, agents/tint/tinted/dis_interpfn.s,
dis_gradient_configure.s, dis_gradient_set_colors.s.
"""
import math, struct, sys
from fractions import Fraction
import numpy as np

from lg_anim import tf_evaluate           # TimingFunction::evaluate @0x18a60227c, double precision

f32 = np.float32


def _rf32(q):
    """Round an exact rational to float32 (RNE) via double when exact enough; used for fused float ops."""
    q = Fraction(q)
    d = float(q)                                # RNE to double
    if Fraction(d) == q:
        return f32(d)
    # double rounding hazard: round directly to float32
    m, e = math.frexp(abs(float(q)))
    # scale so that the float32 mantissa (24 bits) is integral
    sh = 24 - e
    v = q * (Fraction(2) ** sh)
    fl = v.numerator // v.denominator
    rem = v - fl
    if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and fl % 2 == 1):
        fl += 1
    return f32(float(Fraction(fl) / (Fraction(2) ** sh)))


def fma32(a, b, c):
    """AArch64 fmadd (single): a*b + c, one rounding."""
    return _rf32(Fraction(float(f32(a))) * Fraction(float(f32(b))) + Fraction(float(f32(c))))


def fmadd64_to_f32(a, b, c):
    """fmadd d (double, one rounding) followed by fcvt s (second rounding) -- 0x18a843c38..c3c."""
    return f32(float(Fraction(float(a)) * Fraction(float(b)) + Fraction(float(c))))


BUILTIN = {'default': (0.25, 0.1, 0.25), 'linear': (0.0, 0.0, 1.0), 'easeIn': (0.42, 0.0, 1.0),
           'easeOut': (0.0, 0.0, 0.58), 'easeInEaseOut': (0.42, 0.0, 0.58)}   # table @0x18a986538 (float x1,y1,x2)


def get_points(tf):
    """-[CAMediaTimingFunction _getPoints:] @0x18a633f54 (4 floats -> doubles) /
    -[CAMediaTimingFunctionBuiltin _getPoints:] @0x18a602248 (x1,y1,x2 from the table, y2 = 1.0)."""
    if isinstance(tf, str):
        x1, y1, x2 = BUILTIN[tf]
        return (float(f32(x1)), float(f32(y1)), float(f32(x2)), 1.0)
    return tuple(float(f32(v)) for v in tf)


def configure(colors, distances=None, interpolations=None, premultiplied=False):
    """-[CASDFGradientEffect configureLayer:transaction:] @0x18a9000f4 -> the InterpolatedFunction fields.
    colors: straight RGBA already in the context colour space (CA_CGColorGetRGBComponents, 0x18a6a0d18), stored
    as float (fcvtn); headroom per colour (1.0 for SDR colours) is the 5th component.
    flags byte (+0xd) = 0x20 | (distances ? 2 : 0) | (interpolations ? 4 : 0) | (premultiplied ? 0x10 : 0)
    (0x18a900194..1b8). Locations: CFNumberGetValue(kCFNumberFloatType) -> float (0x18a6b67c8).
    Interpolations: one per segment (n-1); a non-CAMediaTimingFunction entry and missing entries = (0,0,1,1)
    (0x18a843324..384)."""
    n = len(colors)
    vals = [[f32(c) for c in col[:4]] + [f32(col[4] if len(col) > 4 else 1.0)] for col in colors]
    # set_locations @0x18a6b6764: min(n, count) numbers via CFNumberGetValue(kCFNumberFloatType); the rest is filled
    # by memset_pattern16 with 1.0f (pattern @0x18a9851d0, call @0x18a6b682c)
    locs = ([f32(d) for d in distances[:n]] + [f32(1.0)] * max(0, n - len(distances))) if distances is not None else None
    interps = None
    if interpolations is not None:
        interps = [get_points(tf) for tf in interpolations[:n - 1]]
        interps += [(0.0, 0.0, 1.0, 1.0)] * (n - 1 - len(interps))
    flags = 0x20 | (2 if distances is not None else 0) | (4 if interpolations is not None else 0) | (0x10 if premultiplied else 0)
    return dict(n=n, values=vals, locations=locs, interps=interps, flags=flags)


def create_color_map(G, half=True, eps=1e-5):
    """Gradient::create_color_map @0x18a843b50. Returns (W x 4 float32 rows, max headroom). For half=True the
    texture is RGBA16F (format 13), 256 texels (0x18a843ba8..bc0); else 512 texels of 8-bit (format 1)."""
    n = G['n']
    if n < 2:
        return None
    W = 256 if half else 512
    step = f32(1.0) / f32(W)                                   # s9   0x18a843be4..bec
    x = f32(step * f32(0.5))                                   # s10  0x18a843bfc
    locs, C, interps = G['locations'], G['values'], G['interps']
    if locs is not None:
        end = locs[0]                                          # s11
        if G['flags'] & 0x20:                                  # byte +0xd bit 5 (0x18a843c18)
            step = f32(f32(locs[n - 1] - locs[0]) / f32(W))    # 0x18a843c1c..c28
            x = fmadd64_to_f32(float(step), 0.5, float(locs[0]))   # 0x18a843c2c..c3c
    else:
        end = f32(0.0)
    if not (abs(float(step)) <= 3.4028234663852886e38):
        return None
    seg_default = f32(1.0) / f32(n - 1)                        # s12  0x18a843cc0..cc8
    start = end                                                # s15
    with np.errstate(divide='ignore', invalid='ignore'):
        inv = f32(1.0) / f32(end - end)                        # s14  (inf)
    k = 0
    i_c0 = i_c1 = 0                                            # x23 / x24 (colour indices)
    it_cur = it_next = 0                                       # x22 / x25 (interp indices)
    premul = bool(G['flags'] & 0x10)                           # word +0xc bit 12 (0x1000)
    out, maxh = [], f32(1.0)
    for i in range(W):
        while not (x < end):                                   # fcmp s10, s11 ; b.mi  (0x18a843d0c)
            i_c0 = i_c1
            k += 1
            new_end = f32(2.0)
            if n <= k:                                         # 0x18a843d34..d40
                end = f32(2.0)
                nxt = it_next
                i_c1 = i_c0
            else:
                new_end = locs[k] if locs is not None else f32(end + seg_default)
                seg = f32(new_end - end)
                i_c1 = i_c0 + 1
                nxt = it_next + (1 if interps is not None else 0)
                if interps is None:
                    it_next = it_cur
                inv = f32(1.0) / seg
            it_cur = it_next
            start = end
            it_next = nxt
            end = new_end
        c0, c1 = C[i_c0], C[i_c1]
        if not (end > start):                                  # 0x18a843d78..d94: constant colour c0
            r, g, b, a, h = c0[0], c0[1], c0[2], c0[3], c0[4]
            premul_now = True
        else:
            t = f32(inv * f32(x - start))                      # 0x18a843d9c..da0
            if interps is not None:                            # 0x18a843da4..dc4
                t = f32(tf_evaluate(interps[it_cur], float(t), eps))
            if not premul:                                     # 0x18a843dd4..dfc (straight interpolation)
                r = fma32(f32(c1[0] - c0[0]), t, c0[0])
                g = fma32(f32(c1[1] - c0[1]), t, c0[1])
                b = fma32(f32(c1[2] - c0[2]), t, c0[2])
                premul_now = True
            else:                                              # 0x18a843e00..e30 (premultiplied interpolation)
                p = [f32(c0[3] * c0[j]) for j in range(3)]
                d = [_rf32(Fraction(float(c1[3])) * Fraction(float(c1[j])) - Fraction(float(p[j]))) for j in range(3)]
                r, g, b = [fma32(d[j], t, p[j]) for j in range(3)]
                premul_now = False
            a = fma32(f32(c1[3] - c0[3]), t, c0[3])            # 0x18a843e3c
            h = c0[4] if c0[4] > c1[4] else c1[4]              # 0x18a843e48..e4c
        if premul_now:                                         # 0x18a843e50..e74
            r, g, b = f32(a * r), f32(g * a), f32(b * a)
        out.append((r, g, b, a))
        if h > maxh: maxh = h
        x = f32(x + step)                                      # 0x18a843f2c
    return np.array(out, dtype=np.float32), maxh


def to_half_texture(rows):
    """fcvtn v1.4h, v2.4s (0x18a843e88): float -> half, round to nearest even."""
    return rows.astype(np.float16)


def tint_gradient():
    """The AppKit tint group's CASDFGradientEffect (dumps3/app2_tinted_*: identical in all 4 variants)."""
    return configure(colors=[(1, 1, 1, 1), (1, 1, 1, 1), (1, 1, 1, 0)], distances=[-1, 0, 10],
                     interpolations=['linear', (0.60938, 0.00663, 0.47124, 0.99115)], premultiplied=True)


if __name__ == '__main__':
    rows, h = create_color_map(tint_gradient())
    pred = to_half_texture(rows)
    for cap in sys.argv[1:]:
        got = np.fromfile(cap, np.float16).reshape(-1, 4)
        same = (pred.view(np.uint16) == got.view(np.uint16)).all(axis=1)
        print('%s: %d/%d texels bit-exact%s' % (cap, same.sum(), len(same),
              '' if same.all() else ', first diff at %d: pred %s got %s' % (np.argmin(same), pred[np.argmin(same)], got[np.argmin(same)])))
