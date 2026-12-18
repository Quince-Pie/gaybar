#!/usr/bin/env python3
"""Tint vibrantColorMatrix of the tinted NSGlassEffectView (extracted by the tint-anim teammate,
work/agents/tint/tintmatrix/tint_model.py; report work/reports/tint_matrix.md). NSGlassEffectView tint vibrantColorMatrix: exact model of how AppKit/SwiftUI/DesignLibrary turn
`NSGlassEffectView.tintColor` into the 4x5 `inputColorMatrix` of the tint group's CASDFLayer
(filter `vibrantColorMatrix`, inputBackdropAware = 1). macOS 26.6.1 (25G76), arm64e.

Pipeline (addresses are unslid dyld-shared-cache addresses; D = DesignLibrary, S = SwiftUICore, A = AppKit):

  NSColor --(1) resolve--> Color.ResolvedHDR (linear extended sRGB float rgba)            [S 0x22df19a10]
          --(2) tint layer builder--> sub_24092d91c(color, opacity scale, scheme, flags)   [D 0x240927c54 -> 0x24092d91c]
          --(3) Material.ForegroundStyle / GroupLayer.Blend.backdropAwareColorMatrix --> CAFilter inputColorMatrix

(1) resolve (S `specialized PlatformColorProvider.resolveHDR(in:)` @0x22df19a10):
    * `_CoreColorDependsOnEnvironment(color, 1)` (S 0x22d991908: isKindOfClass dynamic system colour class) true:
      AppKit definition resolver A 0x184e80e20 -> 0x184e810d8 -> 0x184e80bf0 under the environment's NSAppearance:
      [color colorUsingColorSpace:extendedSRGBColorSpace] getRed:green:blue:alpha: (CGFloat) -> fcvt to Float ->
      Color.Resolved.init(colorSpace: .sRGB, ...) (S 0x22dbdbcc0): each rgb channel sRGB-decoded, alpha as is.
    * otherwise: CGColor = `_CGColorForCoreColor(1, color)` (S 0x22d9917f8) -> Color.Resolved(failableCGColor:)
      (S 0x22e3e083c): colour space identity-compared with the cached spaces
        sRGB, extendedSRGB -> sRGB-decode(Float(c));   displayP3 -> sRGB-decode then P3->sRGB 3x3 (float);
        linearSRGB, extendedLinearSRGB -> Float(c);    any other space -> CGColorCreateCopyByMatchingToColorSpace(
        extendedSRGB, kCGRenderingIntentDefault) (CoreGraphics/ColorSync, NOT modelled here) then sRGB-decode.
      alpha = Float(CGColorGetAlpha).  (The HDR headroom field does not reach the tint matrix.)
(2) D sub_24092d91c with recipe tag 0x23 (the glass tint), inputs: linear rgba, s4 = Parameters.Tinting.opacity
    (D 0x240928578..0x240928584; 1.0 for NSGlassEffectView), colorScheme (== .dark via Equatable, D 0x24092db0c),
    flags bit0 = window key state (flags word bit 1 at the call site D 0x2409285f4; set for a key window).
      non-key                -> YCC^-1 . Sat(0.7) . Luma(black, white) . YCC        (colour-independent)
                                light: black -0.1, white 0.9; dark: black 0.1, white 1.1 (D 0x24092db4c/0x24092dba4)
      key, HSL saturation 0  -> YCC^-1 . Luma(0.95 L, L + 0.1 (1 - L)) . YCC           (D 0x24092dc34)
      key, chromatic         -> Colorize(bright, dark) . YCC^-1 . Levels(0.15, white) . Sat(0) . YCC
                                light: bright = tint, dark = HSL(h, 1.2 S, 0.6 L)       (D 0x24092dfe8)
                                dark : bright = HSL(h, 0.95 S, 1.1 L), dark = tint, white 0.75 (D 0x24092dea8)
    and M[3][3] = (opacity * s4) * M[3][3] (D 0x24092db2c, 0x24092e15c).
(3) the returned _ColorMatrix is stored unchanged in inputColorMatrix (validated bit-exact, see validate_tint_matrix.py).

All arithmetic is IEEE float32 (fmul/fadd/fsub/fdiv, no FMA) except where noted (hue: double).
powf is Apple's libsystem_m powf (applepowf.py, bit-exact port; it is not correctly rounded).
"""
import math, struct, sys, os
from .lg_applepowf import powf, f32, f2u, u2f

def F(u):
    """float32 constant from its bit pattern (as written in the machine code)."""
    return u2f(u)

def fadd(a, b): return f32(a + b)
def fsub(a, b): return f32(a - b)
def fmul(a, b): return f32(a * b)
def fdiv(a, b): return f32(a / b)
def fneg(a): return -a

# ---------------------------------------------------------------- SwiftUICore sRGB transfer (float) ------------------
DEC_T, DEC_LIN, DEC_A, DEC_B, DEC_G = F(0x3d25aee6), F(0x3d9e8391), F(0x3f72a76f), F(0x3d55891a), F(0x4019999a)
ENC_T, ENC_LIN, ENC_G, ENC_A, ENC_B = F(0x3b4d2e1c), F(0x414eb852), F(0x3ed55555), F(0x3f870a3d), F(0xbd6147ae)

def srgb_decode(x):
    """Color.Resolved.init(colorSpace: .sRGB) channel (S 0x22dbdbd70.., same code in failableCGColor 0x22e3e0a48 and
    ResolvedGradient.ColorSpace.convertOut 0x22dbd7c68): sign-symmetric, |x| <= 0.04045 linear, == 1 exact."""
    a = x if x > 0 else fneg(x)                            # fneg; fcmp #0; fcsel gt
    if a <= DEC_T: y = fmul(a, DEC_LIN)                    # b.ls: 0x3d9e8391 = 1/12.92
    elif a == 1.0: y = a
    else: y = powf(fadd(fmul(a, DEC_A), DEC_B), DEC_G)     # (a*0x3f72a76f + 0x3d55891a) ** 0x4019999a
    return y if x > 0 else fneg(y)

def srgb_encode(x):
    """Color.Resolved.red/green/blue getter (S 0x22dbdc774 / 0x22dbdc820 / 0x22dbdc8c8)."""
    a = x if x > 0 else fneg(x)
    if a <= ENC_T: y = fmul(a, ENC_LIN)                    # 0x3b4d2e1c, * 12.92
    elif a == 1.0: y = a
    else: y = fadd(fmul(powf(a, ENC_G), ENC_A), ENC_B)     # powf(a, 0x3ed55555) * 1.055 - 0.055
    return y if x > 0 else fneg(y)

P3 = [[F(0x3f9cc986), F(0xbe6617c2)], [F(0xbd2c0831), F(0x3f855cfb)], [F(0xbca161e5), F(0xbda0f909), F(0x3f8c87fd)]]

def p3_to_linear_srgb(r, g, b):
    """Display P3 (encoded) -> linear sRGB (S failableCGColor 0x22e3e0dac..0x22e3e0e28; same constants and order in
    Color.Resolved.init(colorSpace: .displayP3) 0x22dbdc0ac)."""
    r, g, b = srgb_decode(r), srgb_decode(g), srgb_decode(b)
    R = fadd(fmul(r, P3[0][0]), fmul(g, P3[0][1]))
    G = fadd(fmul(g, P3[1][1]), fmul(r, P3[1][0]))
    B = fadd(fadd(fmul(r, P3[2][0]), fmul(g, P3[2][1])), fmul(b, P3[2][2]))
    return R, G, B

SRGB_SPACES = ('kCGColorSpaceSRGB', 'kCGColorSpaceExtendedSRGB')
P3_SPACES = ('kCGColorSpaceDisplayP3',)
LINEAR_SPACES = ('kCGColorSpaceLinearSRGB', 'kCGColorSpaceExtendedLinearSRGB')

def resolve_static(space, comps, alpha, converted=None):
    """Color.Resolved(failableCGColor:) for the CGColor of a non-dynamic NSColor. `comps` are the CGColor's colour
    components (doubles), `alpha` CGColorGetAlpha. For other spaces pass `converted` = components of
    CGColorCreateCopyByMatchingToColorSpace(extendedSRGB, default intent, cgcolor) (CoreGraphics; not modelled)."""
    a = f32(alpha)
    if space in SRGB_SPACES:
        return [srgb_decode(f32(c)) for c in comps[:3]] + [a]
    if space in P3_SPACES:
        return list(p3_to_linear_srgb(*[f32(c) for c in comps[:3]])) + [a]
    if space in LINEAR_SPACES:
        return [f32(c) for c in comps[:3]] + [a]
    if converted is None:
        raise ValueError('colour space %s needs the CoreGraphics conversion to extended sRGB' % space)
    return [srgb_decode(f32(c)) for c in converted[:3]] + [a]

def resolve_dynamic(ext_srgb_rgba):
    """AppKit A 0x184e80bf0: extended-sRGB components of the colour in the environment's appearance -> Float ->
    Color.Resolved(colorSpace: .sRGB)."""
    r, g, b, a = (f32(c) for c in ext_srgb_rgba)
    return [srgb_decode(r), srgb_decode(g), srgb_decode(b), a]

# ---------------------------------------------------------------- DesignLibrary HSL helpers --------------------------
def rgb_to_hsl(lin_rgb):
    """D sub_240995400: HSL of the sRGB-encoded colour (Color.Resolved getters). Returns (hue radians as double,
    saturation, lightness) exactly as the machine code computes them."""
    r, g, b = srgb_encode(lin_rgb[0]), srgb_encode(lin_rgb[1]), srgb_encode(lin_rgb[2])
    s1 = g if g < r else r                                 # fcmp s10, s9; fcsel mi
    mn = b if b < s1 else s1
    s1 = g if r <= g else r                                # fcmp s9, s10; fcsel ls
    mx = b if s1 <= b else s1
    ssum = fadd(mx, mn)
    L = fmul(ssum, 0.5)
    H = 0.0; S = 0.0
    if not (abs(fsub(mx, mn)) < F(0x39b504f3)):             # fabd; fcmp; b.mi -> achromatic
        d = fsub(mx, mn)
        den = fsub(fsub(2.0, mx), mn) if L > 0.5 else ssum
        S = fdiv(d, den)
        if mx == r:
            H = fadd(6.0 if g < b else 0.0, fdiv(fsub(g, b), d))
        elif mx == g:
            H = fadd(fdiv(fsub(b, r), d), 2.0)
        else:
            H = fadd(fdiv(fsub(r, g), d), 4.0)
    hue = float(fmul(H, 60.0)) * struct.unpack('<d', bytes.fromhex('399d52a246df913f'))[0]   # fcvt d; * pi/180
    return hue, S, L

THIRD, SIXTH, TWO3 = F(0x3eaaaaab), F(0x3e2aaaab), F(0x3f2aaaab)

def _hue2rgb(p, q, t):
    """D sub_24099536c."""
    if t < 0: t = fadd(t, 1.0)
    if t > 1: t = fadd(t, -1.0)
    if t < SIXTH: return fadd(p, fmul(fmul(fsub(q, p), 6.0), t))
    if t < 0.5: return q
    if t < TWO3: return fadd(p, fmul(fmul(fsub(q, p), fsub(TWO3, t)), 6.0))
    return p

def _clamp01(x):
    x = x if x >= 0 else 0.0                               # fcsel ge (NaN -> 0)
    return 1.0 if x > 1.0 else x

def hsl_to_linear(hue, s, l):
    """D sub_240994f6c: HSL -> clamped sRGB-encoded rgb -> Color.Resolved(colorSpace: .sRGB) (linear)."""
    if s == 0.0:
        r = g = b = l
    else:
        h = f32((hue * struct.unpack('<d', bytes.fromhex('f8c1631adca54c40'))[0]) / 360.0)
        q = fsub(fadd(s, l), fmul(s, l)) if not (l < 0.5) else fmul(l, fadd(s, 1.0))
        p = fsub(fadd(l, l), q)
        r = _clamp01(_hue2rgb(p, q, fadd(h, THIRD)))
        g = _clamp01(_hue2rgb(p, q, h))
        b = _clamp01(_hue2rgb(p, q, fadd(h, F(0xbeaaaaab))))
    return [srgb_decode(r), srgb_decode(g), srgb_decode(b)]

# ---------------------------------------------------------------- _ColorMatrix algebra --------------------------------
def matmul(A, B):
    """SwiftUICore `specialized static _ColorMatrix.* infix` @0x22e49f334 (A applied after B; 4x5 row-major floats).
    Summation order from symbolic execution of the NEON code (tools/symneon.py): ((k3 + k2) + k1) + k0, then + A[i][4]."""
    C = [0.0] * 20
    for i in range(4):
        a = A[5 * i:5 * i + 5]
        for j in range(5):
            s = fadd(fadd(fadd(fmul(a[3], B[15 + j]), fmul(a[2], B[10 + j])), fmul(a[1], B[5 + j])), fmul(a[0], B[j]))
            if j == 4: s = fadd(s, a[4])
            C[5 * i + j] = s
    return C

IDENTITY = [1.0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0, 1.0, 0]
YCC = [F(u) for u in (0x3e59b3d0, 0x3f371759, 0x3d93dd98, 0, 0, 0xbdeab368, 0xbec55326, 0x3f000000, 0, 0x3f000000,
                      0x3f000000, 0xbee88ce7, 0xbd3b98c8, 0, 0x3f000000, 0, 0, 0, 0x3f800000, 0)]     # D 0x2409b9730
YCC_INV = [F(u) for u in (0x3f800000, 0, 0x3fc9930c, 0, 0xbf49930c, 0x3f800000, 0xbe3fcb92, 0xbeefaace, 0, 0x3ea7c84b,
                          0x3f800000, 0x3fed844d, 0, 0, 0xbf6d844d, 0, 0, 0, 0x3f800000, 0)]     # D 0x2409b9770

def luma(flag, black, white, M):
    """D sub_240996abc: Y' = black + (white - black) Y (flag 1) or (Y - black) / (white - black) (flag 0)."""
    if white == 1.0 and black == 0.0: return list(M)
    d = fsub(white, black)
    if flag == 1:
        scale, off = d, black
    else:
        inv = fdiv(1.0, d)
        scale = F(0x34000000) if d == 0 else inv
        off = fneg(fmul(scale, black))                     # fnmul
    L = [scale, 0, 0, 0, off, 0, 1.0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0, 1.0, 0]
    return matmul(L, M)

def sat_matrix(sat):
    c = fsub(0.5, fmul(sat, 0.5))
    return [1.0, 0, 0, 0, 0, 0, sat, 0, 0, c, 0, 0, sat, 0, c, 0, 0, 0, 1.0, 0]

def ycc_adjust(flag, black, white, sat, M=IDENTITY):
    """D sub_240995554 (hue argument 0 in every tint call): luma levels and chroma saturation in Rec.709 Y'CbCr."""
    if white == 1.0 and black == 0.0 and sat == 1.0: return list(M)
    T = matmul(YCC, M)
    if flag:
        T = luma(1, black, white, T)
        if sat != 1.0: T = matmul(sat_matrix(sat), T)
    else:
        if sat != 1.0: T = matmul(sat_matrix(sat), T)
        T = luma(0, black, white, T)
    return matmul(YCC_INV, T)

def colorize(c1, c0, M):
    """D sub_240996ba4: per-channel ramp from c0 (Y = 0) to c1 (Y = 1), each blended over black/white by its alpha
    (both alphas are 1.0 in the tint call). c = linear (r, g, b, a)."""
    one = 1.0
    t0 = fsub(one, c0[3]); k0 = fsub(one, t0); z0 = fmul(t0, 0.0)
    t1 = fsub(one, c1[3]); k1 = fsub(one, t1)
    A = [0.0] * 20
    for i, enc in enumerate((srgb_encode, srgb_encode, srgb_encode)):
        lo = fadd(z0, fmul(k0, enc(c0[i])))
        hi = fadd(t1, fmul(k1, enc(c1[i])))
        A[6 * i] = fsub(hi, lo)
        A[5 * i + 4] = lo
    A[18] = 1.0
    return matmul(A, M)

# ---------------------------------------------------------------- the tint matrix ------------------------------------
K_BLACK, K_WHITE_DARK = F(0x3e19999a), F(0x3f400000)
NOKEY = {False: (F(0xbdcccccd), F(0x3f666666)), True: (F(0x3dcccccd), F(0x3f8ccccd))}
NOKEY_SAT = F(0x3f333333)

def tint_matrix(lin_rgba, dark, key, tint_opacity=1.0):
    """D sub_24092d91c for the glass tint recipe (tag 0x23). lin_rgba: Color.Resolved (linear float rgba) of the tint.
    Returns the 20 floats of inputColorMatrix (row-major 4x5)."""
    r, g, b, a = (f32(v) for v in lin_rgba)
    alpha = fmul(a, f32(tint_opacity))                      # fmul s15, s8, s15
    if not key:
        black, white = NOKEY[dark]
        M = ycc_adjust(1, black, white, NOKEY_SAT)
    else:
        hue, S, L = rgb_to_hsl((r, g, b))
        if S == 0.0:
            black = fadd(fmul(L, F(0x3f733333)), fmul(fsub(1.0, L), 0.0))
            white = fadd(L, fmul(fsub(1.0, L), F(0x3dcccccd)))
            M = ycc_adjust(1, black, white, 1.0)
        else:
            if not dark:
                c1 = [r, g, b, 1.0]
                c0 = hsl_to_linear(hue, fmul(S, F(0x3f99999a)), fmul(L, F(0x3f19999a))) + [1.0]
                white = 1.0
            else:
                c1 = hsl_to_linear(hue, fmul(S, F(0x3f733333)), fmul(L, F(0x3f8ccccd))) + [1.0]
                c0 = [r, g, b, 1.0]
                white = F(0x3f400000)
            adj = ycc_adjust(0, K_BLACK, white, 0.0)
            M = colorize(c1, c0, adj)
    M = list(M)
    M[18] = fmul(alpha, M[18])
    return M

# ---------------------------------------------------------------- tint colour animation ------------------------------
# NSGlassEffectView.animator.tintColor = c inside NSAnimationContext: AppKit adds a CABasicAnimation (keyPath "tintColor",
# fillMode removed, the context's duration / timingFunction; none = linear) that +[NSAnimationManager performAnimations:]
# applies on every display-link callback with time = the display link's targetTimestamp (A 0x184b5bdc0):
# -[CABasicAnimation applyForTime:presentationObject:modelObject:] (QuartzCore 0x18a633868) interpolates the colour on
# the client side and sets it with setValue:forKeyPath: (so every frame's tint is a static extended-sRGB NSColor and
# the matrix is tint_matrix() of that colour).
# Requires the Task B port of CA::Render::Timing / TimingFunction (agents/tint/anim/tools/catiming.py).

def ca_animation_fraction(T, time, tf=None):
    """mapAnimationTime (QuartzCore 0x18a633d58): Timing::map_parent_to_active (0x18a8e9e20), map_active_to_local
    (0x18a633ec4), / duration; timing function via -[CAMediaTimingFunction _solveForInput:] (0x18a6021cc):
    float(TimingFunction::evaluate(points, (double)float(t), eps 1e-5 @0x18a983588)). T as in catiming (begin,
    duration, speed, timeOffset, repeatCount, autoreverses, fillForwards/Backwards). Returns None when inactive.
    applyForTime then uses: <= 0 -> fromValue, >= 1 -> toValue, else float(fraction) (0x18a633968..0x18a6339f8)."""
    from .lg_anim import tf_evaluate, map_parent_to_active, map_active_to_local
    a = map_parent_to_active(T, time)
    if a is None: return None
    u = map_active_to_local(T, a) / T['duration']
    if tf is not None:
        u = float(f32(tf_evaluate([f32(v) for v in tf], float(f32(u)), 1e-05)))
    return u

def ca_colour_lerp(from_rgba, to_rgba, fraction):
    """-[NSColor CA_interpolateValue:byFraction:] (A 0x1851c5898) -> CGColor_interpolateValue (QuartzCore 0x18a8cc534):
    both colours as CA_CGColorGetRGBComponents(c, CAGetColorSpace(35)) doubles (extended sRGB; r, g, b, a), then per
    component fmla: from + (to - from) * (double)float(fraction) with one rounding; the result NSColor is
    colorWithCGColor: of an extended-sRGB CGColor (headroom = max of the two)."""
    f = float(f32(fraction))
    return [math.fma(t - a, f, a) for a, t in zip(from_rgba, to_rgba)]

def animated_tint_matrix(from_rgba, to_rgba, T, time, dark, key, tf=None, tint_opacity=1.0):
    """Matrix committed for one display-link frame of a tint colour animation (from/to: extended-sRGB rgba doubles as
    CA reads them). Before the start / after the end AppKit's model value is used instead (tint_matrix of it)."""
    u = ca_animation_fraction(T, time, tf)
    if u is None: return None
    c = from_rgba if u <= 0 else (to_rgba if u >= 1 else ca_colour_lerp(from_rgba, to_rgba, u))
    return tint_matrix(resolve_static('kCGColorSpaceExtendedSRGB', c[:3], c[3]), dark, key, tint_opacity)

def matrix_hex(M):
    return ['%08x' % f2u(v) for v in M]

if __name__ == '__main__':
    # quick demo: systemBlue (light appearance: extended sRGB 0, 0.5333, 1)
    lin = resolve_dynamic([0.0, 0.5333333611488342, 1.0, 1.0])
    for dark in (False, True):
        for key in (True, False):
            print('dark' if dark else 'light', 'key' if key else 'nokey', ' '.join('%.9g' % v for v in tint_matrix(lin, dark, key)))
