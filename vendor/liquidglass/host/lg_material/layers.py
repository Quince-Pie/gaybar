#!/usr/bin/env python3
"""model/layers.py -- DesignLibrary/SwiftUICore (macOS 26.6.1 25G76, arm64e dyld cache, unslid addresses) from the final
GlassMaterialProvider recipe to the values found in the NSGlassEffectView layer-tree dump (keys of tools/flatten.py).

Entry points
  layer_tree(params, tail, cfg, env, geom)   -> CALayer subtree below NSGlassEffectView's SwiftUI.SDFLayer (jdump.h format)
  layer_values(params, tail, cfg, env, geom) -> tools/flatten.flatten(layer_tree(...))  (the dump's flat keys)

Inputs
  params  tools/dlstructs.params() of ResolvedRecipe.parameters (recipe blob bytes 0x000..0x401) as it arrives at the
          layer builder sub_240922488 (breakpoint 0x24092362c = "env_recipe" stage, right after sub_2409801bc).
  tail    ResolvedRecipe fields after the parameters (swift-dump: layers, flags, colorScheme, optimizationLevel,
          contentEffect):
            'layers'            u64 @0x408  read at 0x2409236c4 (ldr x22,[x22,#0x408])
            'flags'             u64 @0x410  read at 0x2409236c8 (ldr x20,[x11,#0x410]) (EnvironmentFlags)
            'colorScheme'       u8  @0x418  (0 light, 1 dark) -- only used to pick the default face foreground input
            'optimizationLevel' u8  @0x419  metadata offset [x21+0x20], 0x240923638 (0 disabled, 1 lossless, 2 lossy)
            'contentEffect'     u8  @0x41a  metadata offset [x21+0x24] -> [x19+0x80] (2 = lens, 0x240925088)
  cfg     unused by the transcribed paths (kept for interface stability)
  env     unused by the transcribed paths (pixelLength comes from geom['scale'])
  geom    {'w','h','radius'}: NSGlassEffectView size and cornerRadius (points)
          optional: 'scale' (display scale, default 2 -> contentsScale of the content layers, pixelLength = 1/scale),
          'interaction' (NSGlassEffectView interaction state 0/1/2 -> face foreground alpha, INTERACTION_ALPHA),
          'foreground' (explicit face input {'color','colorScheme','tintKind'}, overrides the defaults),
          'designIdiom' (DesignLibrary __Key_designIdiom environment byte, default 0 = not 4),
          'focusOffset' (GlassMaterialProvider.Resolved.focusOffset (x, y), default (0, 0)),
          'lensSubstrate' (result of sub_2409221fc, default True).

All float32 steps are done with numpy.float32 exactly as the machine code does them (fmul/fadd separately, no FMA);
doubles are Python floats.  Every function names the address it transcribes.
"""
import math
import struct
from decimal import Decimal, getcontext

import numpy as np

F = np.float32


# ----------------------------------------------------------------------------------------------------------------------
# AArch64 compare/select helpers (fcmp NZCV semantics incl. unordered) -- used to transcribe branchy code literally.
# ----------------------------------------------------------------------------------------------------------------------
class Cmp:
    """Result of `fcmp a, b`: condition predicates with AArch64 semantics (unordered: N=0 Z=0 C=1 V=1)."""
    __slots__ = ('n', 'z', 'c', 'v')

    def __init__(self, a, b):
        a = float(a); b = float(b)
        if a != a or b != b:
            self.n, self.z, self.c, self.v = 0, 0, 1, 1
        elif a == b:
            self.n, self.z, self.c, self.v = 0, 1, 1, 0
        elif a < b:
            self.n, self.z, self.c, self.v = 1, 0, 0, 0
        else:
            self.n, self.z, self.c, self.v = 0, 0, 1, 0

    eq = property(lambda s: s.z == 1)
    ne = property(lambda s: s.z == 0)
    ge = property(lambda s: s.n == s.v)
    lt = property(lambda s: s.n != s.v)
    gt = property(lambda s: s.z == 0 and s.n == s.v)
    le = property(lambda s: s.z == 1 or s.n != s.v)
    hi = property(lambda s: s.c == 1 and s.z == 0)
    ls = property(lambda s: s.c == 0 or s.z == 1)
    mi = property(lambda s: s.n == 1)
    pl = property(lambda s: s.n == 0)


def fminnm(a, b):
    """fminnm: NaN-avoiding minimum (a quiet NaN operand yields the other operand); min(-0,+0) = -0."""
    a = float(a); b = float(b)
    if a != a: return b
    if b != b: return a
    if a == b: return a if math.copysign(1, a) < 0 else b
    return a if a < b else b


def fmaxnm(a, b):
    a = float(a); b = float(b)
    if a != a: return b
    if b != b: return a
    if a == b: return a if math.copysign(1, a) > 0 else b
    return a if a > b else b


# ----------------------------------------------------------------------------------------------------------------------
# libm calls (Apple libsystem_m).  Implemented as correctly rounded results (Decimal, 60 digits); every captured value
# they feed was reproduced bit-exactly (see tools/validate_layers.py).  Apple's libm is not documented as correctly
# rounded in general, so an input whose exact result lies extremely close to a rounding boundary is not established.
# ----------------------------------------------------------------------------------------------------------------------
getcontext().prec = 60


def _round_to_f32(d):
    """Round a Decimal to the nearest float32 (ties to even) exactly."""
    x = float(d)                 # correctly rounded double
    f = F(x)
    # double rounding guard: compare the exact decimal with the midpoint(s) of f's float32 neighbours
    lo = np.nextafter(f, F(-np.inf)); hi = np.nextafter(f, F(np.inf))
    cands = [lo, f, hi]
    best = min(cands, key=lambda c: (abs(Decimal(float(c)) - d), int(np.frombuffer(F(c).tobytes(), np.uint32)[0]) & 1))
    return F(best)


def libm_log(x):
    """log (double) @ libsystem_m (unslid 0x1902b4180), called from sub_24092782c at 0x2409278a4.  Apple's log is not
    correctly rounded on this call's domain (23,447 of 56,455,332 inputs differ from the correctly rounded value);
    model/applelog.py is the bit-exact port (exhaustively equal to the system log on the whole domain)."""
    from . import applelog
    return applelog.log(x)


import sys as _sys_pow
from . import lg_applepowf as _applepowf                                # bit-exact Apple libsystem_m powf (not copied)


def libm_powf(x, y):
    """powf (float) @ libsystem_m, called from sub_240917ffc at 0x240918070 and SwiftUICore Color.Resolved getters.
    Apple's powf is not correctly rounded (work/reports/tint_matrix.md section 6); liquidglass/host/lg_applepowf.py is
    the bit-exact port (C twin equal to the system powf for every normal x in [1.2e-38, 64) with y = 2.4f and
    0x3ed55555, the two exponents used here)."""
    x = F(x); y = F(y)
    return F(_applepowf.powf(float(x), float(y)))


# ----------------------------------------------------------------------------------------------------------------------
# SwiftUICore _ColorMatrix (4x5 row-major float32, m11..m45) and the DesignLibrary colour-matrix builders.
# ----------------------------------------------------------------------------------------------------------------------
IDENT = [F(1), F(0), F(0), F(0), F(0), F(0), F(1), F(0), F(0), F(0), F(0), F(0), F(1), F(0), F(0), F(0), F(0), F(0), F(1), F(0)]


def cm_mul(A, B):
    """SwiftUICore `specialized static _ColorMatrix.* infix` @0x22e49f334 (wrapper @0x22e49d1fc), A = x0, B = x1.
    Operation order recovered by symbolic execution of the NEON code (forkA/symneon.py):
      C[i][j] = ((A[i][3]*B[3][j] + A[i][2]*B[2][j]) + A[i][1]*B[1][j]) + A[i][0]*B[0][j]  (+ A[i][4] for j = 4),
    every product/sum rounded to float32, no FMA."""
    C = [F(0)] * 20
    for i in range(4):
        a = A[5 * i:5 * i + 5]
        for j in range(5):
            s = F(F(a[3] * B[15 + j]) + F(a[2] * B[10 + j]))
            s = F(s + F(a[1] * B[5 + j]))
            s = F(s + F(a[0] * B[j]))
            if j == 4:
                s = F(s + a[4])
            C[5 * i + j] = s
    return C


# RGB -> Y'CbCr (BT.709) rows @0x2409b9730..0x2409b975f + row 3 @0x2409b3450; inverse @0x2409b9770..0x2409b979f + @0x2409b3450
A_YCC = [F(v) for v in (0.2125999927520752, 0.7152000069618225, 0.0722000002861023, 0.0, 0.0,
                        -0.11460000276565552, -0.3853999972343445, 0.5, 0.0, 0.5,
                        0.5, -0.45419999957084656, -0.04580000042915344, 0.0, 0.5,
                        0.0, 0.0, 0.0, 1.0, 0.0)]
B_YCC = [F(v) for v in (1.0, 0.0, 1.5748000144958496, 0.0, -0.7874000072479248,
                        1.0, -0.18729999661445618, -0.46810001134872437, 0.0, 0.3276999890804291,
                        1.0, 1.8555999994277954, 0.0, 0.0, -0.9277999997138977,
                        0.0, 0.0, 0.0, 1.0, 0.0)]


def _T_bw(black, white, flag):
    """sub_240996abc body: luma remap row 0 = (a, 0, 0, 0, c); rows 1..3 identity (0x2409b6188 = (0,1), 0x2409b3040 = (1,0))."""
    s1 = F(white - black)                                     # 0x240996b08 fsub s1, s1, s0
    if flag == 1:                                              # 0x240996b0c..10: w0 == 1 -> keep (w-b, b)
        a, c = s1, black
    else:
        inv = F(F(1.0) / s1)                                   # 0x240996b14 fdiv s2, 1.0, s1
        a = F(1.1920928955078125e-07) if s1 == 0 else inv      # 0x240996b18..20 (movi.2s v1,#0x34,lsl#24 when w-b == 0)
        c = F(-(a * black))                                     # 0x240996b24 fnmul s0, s1, s0
    return [a, F(0), F(0), F(0), c, F(0), F(1), F(0), F(0), F(0), F(0), F(0), F(1), F(0), F(0), F(0), F(0), F(0), F(1), F(0)]


def ycc_black_white(M, flag, black, white):
    """sub_240996abc(x20 = M, w0 = flag, s0 = black, s1 = white): identity when white == 1 && black == 0 (0x240996ad4..e4)."""
    black = F(black); white = F(white)
    if white == F(1) and black == F(0):
        return list(M)
    return cm_mul(_T_bw(black, white, flag), M)                # 0x240996b78 _ColorMatrix.*(T, M)


def _S_sat(sat):
    """saturation matrix built inline in sub_240995554 at 0x2409956c4..0x240995710 (row 3 @0x2409b3460)."""
    k = F(F(0.5) - F(sat * F(0.5)))                            # fmul s1, s10, 0.5 ; fsub s0, 0.5, s1
    return [F(1), F(0), F(0), F(0), F(0), F(0), sat, F(0), F(0), k, F(0), F(0), sat, F(0), k, F(0), F(0), F(0), F(1), F(0)]


def ycc_matrix(M, flag, black, white, sat, hue_is_zero=True):
    """sub_240995554(x20 = M, w0 = flag, s0 = black, s1 = white, s2 = saturation, d3 = hue Angle) -> matrix.
    Early exit (0x24099558c..0x2409955cc): white == 1 && black == 0 && sat == 1 && hue == 0 -> M.
    flag set   (0x2409955ec..): B * [S] * T(b,w) * (A * M)      (T via sub_240996abc with flag 1)
    flag clear (0x240995664..): B * T'(b,w) * [S] * (A * M)     (T' = inverse remap, sub_240996abc with flag 0)
    The hue Angle only takes part in the identity test (no rotation is applied on this path)."""
    black = F(black); white = F(white); sat = F(sat)
    if white == F(1) and black == F(0) and sat == F(1) and hue_is_zero:
        return list(M)
    P = cm_mul(A_YCC, M)                                       # 0x240995620 / 0x240995698
    if flag & 0xff:
        Q = ycc_black_white(P, 1, black, white)                # 0x240995638
        R = Q if sat == F(1) else cm_mul(_S_sat(sat), Q)       # 0x240995640 / 0x240995720
    else:
        R = P if sat == F(1) else cm_mul(_S_sat(sat), P)       # 0x2409956a0 / 0x2409957c0
        R = ycc_black_white(R, 0, black, white)                # 0x2409957d8
    return cm_mul(B_YCC, R)                                    # 0x240995818


def fill_normal(M, c):
    """sub_240995864(x20 = M, s0..s3 = fill colour (linear r, g, b, a)): out = (1-a)*M + a*Fc, Fc rows
    (0,0,0,0,R) (0,0,0,0,G) (0,0,0,0,B) (0,0,0,1,0) with R, G, B = Color.Resolved.red/green/blue getters (sRGB).
    Element order from symbolic execution: F(a*Fc[k]) + F((1-a)*M[k]) (m18: a + F(M18*(1-a)))."""
    a = F(c[3])
    rgb = (srgb_encode(c[0]), srgb_encode(c[1]), srgb_encode(c[2]))
    na = F(F(1) - a)
    out = []
    for k in range(20):
        if k == 18:
            out.append(F(a + F(M[k] * na)))
            continue
        fk = rgb[k // 5] if (k % 5 == 4 and k < 15) else F(0)
        out.append(F(F(a * fk) + F(na * M[k])))
    return out


def fill_dodge(M, c):
    """sub_2409959dc(x20 = M, s0..s3 = colour): per channel x = min(a*C, 0.99609375) (fcsel gt, 0x3f7f0000),
    k = x/(1-x) + 1; result = diag(kr, kg, kb, 1) * M (_ColorMatrix.* at 0x240995ae4)."""
    a = F(c[3])
    ks = []
    for ch in range(3):
        x = F(a * srgb_encode(c[ch]))
        x = F(0.99609375) if Cmp(x, F(0.99609375)).gt else x
        ks.append(F(F(x / F(F(1) - x)) + F(1)))
    D = [ks[0], F(0), F(0), F(0), F(0), F(0), ks[1], F(0), F(0), F(0), F(0), F(0), ks[2], F(0), F(0),
         F(0), F(0), F(0), F(1), F(0)]
    return cm_mul(D, M)


def fill_burn(M, c):
    """sub_240995b24(x20 = M, s0..s3 = colour): per channel y = a + (1-a)*C, k = (y < 0.00390625) ? 9999 : 1/y
    (0x3b800000, 0x461c3c00); rows (k, 0, 0, 0, 1-k) etc.; result = Burn * M (_ColorMatrix.* at 0x240995c4c)."""
    a = F(c[3]); na = F(F(1) - a)
    ks = []
    for ch in range(3):
        y = F(a + F(na * srgb_encode(c[ch])))
        inv = F(F(1) / y)
        ks.append(F(9999.0) if Cmp(y, F(0.00390625)).mi else inv)
    Bm = [ks[0], F(0), F(0), F(0), F(F(1) - ks[0]), F(0), ks[1], F(0), F(0), F(F(1) - ks[1]),
          F(0), F(0), ks[2], F(0), F(F(1) - ks[2]), F(0), F(0), F(0), F(1), F(0)]
    return cm_mul(Bm, M)


def quantize_matrix(M, eps=F(1e-12), q=F(1e-4)):
    """sub_240995c90(x20 = M, s0 = eps, s1 = q): |m| < eps -> 0 (fcmgt/bic), then frinta(m / q) * q in float32.
    Called from the highlight builder with eps = 0x2b8cbccc (1e-12), q = 0x38d1b717 (1e-4) at 0x2409215dc..0x2409215fc."""
    out = []
    for m in M:
        m = F(m)
        if F(-eps) < m < eps:
            m = F(0)
        r = F(m / q)
        if r == r and abs(r) != np.inf:
            r = F(math.copysign(math.floor(abs(float(r)) + 0.5), float(r)))   # frinta: round half away from zero
        out.append(F(r * q))
    return out


# ----------------------------------------------------------------------------------------------------------------------
# Colour conversion SwiftUICore Color.Resolved (stores linear extended-sRGB floats).
# ----------------------------------------------------------------------------------------------------------------------
def srgb_encode(x):
    """Color.Resolved.red/green/blue.getter @0x22dbdc774/0x22dbdc820/0x22dbdc8c8 (linear -> sRGB, sign preserved)."""
    x = F(x)
    a = x if x > 0 else F(-x)                                  # fneg/fcmp/fcsel gt
    if a <= F(0.0031308000907301903):                          # 0x3b4d2e1c
        y = F(a * F(12.920000076293945))                       # 0x414eb852
    elif a == F(1):
        y = F(1)
    else:
        y = F(F(libm_powf(a, F(0.4166666567325592)) * F(1.0549999475479126)) + F(-0.054999999701976776))
    return y if x > 0 else F(-y)


def srgb_decode(x):
    """Color.Resolved.init(colorSpace: .sRGB, ...) component conversion @0x22dbdbd70 (sRGB -> linear)."""
    x = F(x)
    a = x if x > 0 else F(-x)
    if a <= F(0.040449999272823334):                           # 0x3d25aee6
        y = F(a * F(0.07739938050508499))                      # 0x3d9e8391
    elif a == F(1):
        y = F(1)
    else:
        y = libm_powf(F(F(a * F(0.9478673338890076)) + F(0.052132703363895416)), F(2.4000000953674316))
    return y if x > 0 else F(-y)


def cgcolor(c):
    """Color.Resolved (linear) -> CGColor in kCGColorSpaceExtendedSRGB as dumped (components widened to double).
    Only 0/1 components occur in the captures, for which the conversion is the identity (srgb_encode(0/1) = 0/1);
    alpha is not converted."""
    if c is None:
        return None
    r, g, b, a = c
    return (float(srgb_encode(r)), float(srgb_encode(g)), float(srgb_encode(b)), float(F(a)), 'kCGColorSpaceExtendedSRGB')


# ----------------------------------------------------------------------------------------------------------------------
# BackgroundFilter (DesignLibrary GlassMaterialProvider.BackgroundFilter, 504 bytes) and the glassBackground inputs.
# ----------------------------------------------------------------------------------------------------------------------
ZERO_YCC = {'black': 0.0, 'white': 0.0, 'saturation': 0.0, 'normalFill': None, 'dodgeFill': None, 'burnFill': None}


def background_filter(params, flags, layer_index=0):
    """sub_24091bd00(x8 = bf, x0 = params, x1 = layerIndex, x2 = flags): field copy of the optional parameter groups;
    a nil group becomes all-zero with nil colours (0x24091bd00 decompile: `if (tag == 1) { ...0... }`).
    Called from the backdrop builder sub_240918fa8 at 0x240919334 with x1 = 0 and x2 = ResolvedRecipe.flags."""
    def opt(name, zero):
        v = params.get(name)
        return v if v is not None else zero
    return {
        'layerIndex': layer_index,
        'shadow': opt('shadow', {'offset': (0.0, 0.0), 'amount': 0.0, 'height': 0.0, 'inset': 0.0, 'blurRadius': 0.0,
                                 'shadowRadius': 0.0, 'ycc': ZERO_YCC, 'opacity': 0.0, 'vibrancyContribution': 0.0}),
        'blur': opt('blur', {'radius': 0.0, 'distances': (0.0,) * 5, 'opacities': (0.0,) * 5, 'opacity': 0.0}),
        'refraction': opt('refraction', {'innerHeight': 0.0, 'innerAmount': 0.0, 'outerHeight': 0.0, 'outerAmount': 0.0,
                                         'outerDistances': (0.0, 0.0), 'outerOpacity': 0.0}),
        'face': opt('faceEffects', {'opacity': 0.0, 'ycc': ZERO_YCC}),
        'bleed': opt('edgeBleed', {'amount': 0.0, 'height': 0.0, 'blurRadius': 0.0, 'opacity': 0.0, 'distances': (0.0, 0.0),
                                   'ycc': ZERO_YCC, 'useDarkenBlending': 0}),
        'sdr': opt('sdrAdjustment', {'headroomTransitionPoint': 0.0, 'shadowOpacityShift': 0.0,
                                     'faceDimming': {'whitePointShift': 0.0, 'distances': (0.0, 0.0)}}),
        'flags': flags,
    }


def input_clamp(bf):
    """sub_240917ffc (x20 = bf) -> Float? : nil when flags bit 21 (byte 0x1f2 bit 5, 0x24091800c..10);
    else sign(w) * max(1, srgb->linear(|w|)) with w = face.ycc.white (bf+0x11c), fmaxnm at 0x2409180a0."""
    if (bf['flags'] >> 21) & 1:
        return None
    s8 = F(bf['face']['ycc']['white'])
    s1 = s8 if s8 > 0 else F(-s8)                              # 0x240918018..20
    if Cmp(s1, F(0.040449999272823334)).ls:                    # 0x3d25aee6
        s0 = F(s1 * F(0.07739938050508499))                    # 0x3d9e8391
    elif s1 == F(1):
        s0 = F(1)
    else:
        s0 = libm_powf(F(F(s1 * F(0.9478673338890076)) + F(0.052132703363895416)), F(2.4000000953674316))
    s0 = s0 if s8 > 0 else F(-s0)                              # 0x240918090..98
    return F(fmaxnm(s0, 1.0))                                  # 0x2409180a0


def glass_background_inputs(bf, sublayer_name='@0'):
    """sub_24091848c (CAFilterProvider.resolve witness for BackgroundFilter, conformance @0x2409b30bc, thunk 0x240918f40):
    creates CAFilter(type: glassBackground) and sets 55 inputs with __CAFilterSetInput @0x240870e8c (index -> key table
    in cafilter_input_index.txt).  Float fields are bridged as Float NSNumbers ($sSf...), Double fields as CGFloat."""
    sh, bl, rf, fc, be, sd = bf['shadow'], bf['blur'], bf['refraction'], bf['face'], bf['bleed'], bf['sdr']
    f32 = lambda v: float(F(v))
    g = {}
    g['inputSourceSublayerName'] = sublayer_name              # idx 54, CAFilterContext.sdfSublayerName(at: layerIndex) 0x2409184f8
    g['inputShadowOffset'] = (float(sh['offset'][0]), float(sh['offset'][1]))   # 50 CGSize 0x240918568
    g['inputShadowAmount'] = float(sh['amount'])              # 42
    g['inputShadowHeight'] = float(sh['height'])              # 49
    g['inputShadowDistanceOffset'] = float(sh['inset'])       # 48
    g['inputShadowBlurRadius'] = float(sh['blurRadius'])      # 43
    g['inputShadowRadius'] = float(sh['shadowRadius'])        # 52
    g['inputShadowColorMatrixBlack'] = f32(sh['ycc']['black'])        # 44 Float
    g['inputShadowColorMatrixWhite'] = f32(sh['ycc']['white'])        # 47 Float
    g['inputShadowColorMatrixSaturation'] = f32(sh['ycc']['saturation'])  # 46 Float
    g['inputShadowColorMatrixFillColor'] = cgcolor(sh['ycc']['normalFill'])  # 45 (nil tag bf+0x5c) 0x2409186a8
    g['inputShadowOpacity'] = f32(sh['opacity'])              # 51 Float
    g['inputShadowVibrancyContribution'] = float(sh['vibrancyContribution'])  # 53 CGFloat
    g['inputBlurRadius'] = float(bl['radius']) * 0.5          # 21: fmul d0, d0, 0.5 at 0x240918764
    for i in range(5):
        g['inputBlurDistance%d' % i] = float(bl['distances'][i])                        # 11..15
        g['inputBlurOpacity%d' % i] = float(F(F(bl['opacities'][i]) * F(bl['opacity'])))  # 16..20 fmul s, s, s14
    g['inputInnerRefractionAmount'] = float(rf['innerAmount'])    # 29
    g['inputInnerRefractionHeight'] = float(rf['innerHeight'])    # 30
    g['inputOuterRefractionAmount'] = float(rf['outerAmount'])    # 32
    g['inputOuterRefractionHeight'] = float(rf['outerHeight'])    # 33
    g['inputRefractionDistance0'] = float(rf['outerDistances'][0])  # 34
    g['inputRefractionDistance1'] = float(rf['outerDistances'][1])  # 35
    g['inputRefractionOpacity'] = f32(rf['outerOpacity'])        # 36 Float
    g['inputFaceOpacity'] = f32(fc['opacity'])                  # 28
    g['inputFaceColorMatrixBlack'] = f32(fc['ycc']['black'])     # 24
    g['inputFaceColorMatrixWhite'] = f32(fc['ycc']['white'])     # 27
    g['inputFaceColorMatrixSaturation'] = f32(fc['ycc']['saturation'])  # 26
    g['inputFaceColorMatrixFillColor'] = cgcolor(fc['ycc']['normalFill'])  # 25 (nil tag bf+0x134) 0x240918abc
    g['inputBleedAmount'] = float(be['amount'])                 # 0
    g['inputBleedHeight'] = float(be['height'])                 # 9
    g['inputBleedBlurRadius'] = float(be['blurRadius'])         # 1
    g['inputBleedOpacity'] = f32(be['opacity'])                 # 10 Float
    g['inputBleedDistance0'] = f32(be['distances'][0])          # 7 Float
    g['inputBleedDistance1'] = f32(be['distances'][1])          # 8 Float
    g['inputBleedColorMatrixBlack'] = f32(be['ycc']['black'])   # 2
    g['inputBleedColorMatrixWhite'] = f32(be['ycc']['white'])   # 5
    g['inputBleedColorMatrixSaturation'] = f32(be['ycc']['saturation'])  # 4
    g['inputBleedColorMatrixFillColor'] = cgcolor(be['ycc']['normalFill'])  # 3 (nil tag bf+0x1a0) 0x240918c9c
    g['inputBleedDarkenBlend'] = int(be['useDarkenBlending'] & 1)  # 6 Bool (bf+0x1c9 & 1) 0x240918cf4
    s8 = F(sd['shadowOpacityShift']); s9 = F(sd['faceDimming']['whitePointShift'])
    d11, d10 = sd['faceDimming']['distances']
    en = 0                                                     # 39 inputSDRHoldingToneEnabled, 0x240918d18..58
    if not Cmp(s8, 0.0).eq and not Cmp(s9, 1.0).eq:
        en = 1 if Cmp(d11, 0.0).ne else (1 if Cmp(d10, 0.0).ne else 0)
    g['inputSDRHoldingToneEnabled'] = en
    g['inputMaxHeadroom'] = f32(sd['headroomTransitionPoint'])  # 31 Float
    g['inputSDRGradientDistance0'] = float(d11)                 # 37 CGFloat
    g['inputSDRGradientDistance1'] = float(d10)                 # 38 CGFloat
    g['inputSDRHoldingToneWhite'] = f32(s9)                     # 40 Float
    g['inputSDRShadowOpacity'] = f32(s8)                        # 41 Float
    cl = input_clamp(bf)                                       # 22/23 set only when non-nil (0x240918e2c..0x240918e7c)
    g['inputClamp'] = None if cl is None else float(cl)
    g['inputClampPreserveHue'] = None if cl is None else 0
    return g


# ----------------------------------------------------------------------------------------------------------------------
# CAFilterProvider.sdfBackdropMargin witness sub_240918f4c -> sub_2409180b4 (CABackdropLayer.marginWidth).
# ----------------------------------------------------------------------------------------------------------------------
def shadow_extent_factor(opacity):
    """sub_24092782c(s0 = opacity) -> d0."""
    d1 = float(F(opacity))                                     # fcvt d1, s0
    if Cmp(d1, 0.505).ge:                                      # 0x3fe028f5c28f5c29, b.ge 0x2409278e0
        d0 = fminnm(d1, 1.0)
        d0 = (d0 + -0.505) / 0.495                             # 0xbfe028f5c28f5c29, 0x3fdfae147ae147ae
        return d0 * 0.05 + 1.65                                # 0x3fa999999999999a, 0x3ffa666666666666
    if Cmp(d1, 0.005).ls:                                      # 0x3f747ae147ae147b, b.ls ret(0)
        return 0.0
    d0 = d1 + -0.005
    d0 = d0 if Cmp(d0, 0.0).ge else 0.0                        # fcsel d0, d0, d8(0), ge
    d0 = d0 + d0
    d0 = libm_log(d0) * 0.3 + 1.65                             # 0x3fd3333333333333, 0x3ffa666666666666 (separate fmul/fadd)
    return 0.0 if Cmp(d0, 0.0).lt else d0                      # fcsel d0, d8, d0, lt


def sdf_backdrop_margin(bf):
    """sub_2409180b4 (x20 = BackgroundFilter) -> CGFloat; a literal block-by-block transcription (block = address)."""
    sh, bl, rf, be = bf['shadow'], bf['blur'], bf['refraction'], bf['bleed']
    d10, d11 = sh['offset']; d12 = sh['amount']; d13 = sh['inset']; d14 = sh['shadowRadius']
    s8 = F(sh['opacity']); d9 = sh['vibrancyContribution']
    d0 = shadow_extent_factor(s8)                              # 0x2409180ec
    d2 = abs(d12)
    d3 = -d13
    d3 = 0.0 if Cmp(d13, 0.0).ge else d3                       # fcsel d3, d1(0), d3, ge
    d2 = d2 + d3
    d0 = d14 * d0
    d0 = d0 if Cmp(d2, d0).ls else d2
    d2, d3 = abs(d10), abs(d11)
    d2 = d3 if Cmp(d2, d3).ls else d2
    d0 = d2 + d0
    if Cmp(float(s8), 0.0).le or not Cmp(d9, 0.0).gt:          # 0x240918128..34 -> 0x240918138
        d0 = d0 * 0.0
    d1 = bl['radius']; d6, d5, d4, d2, d3 = bl['distances']
    s_oo = F(rf['outerOpacity']); ia = rf['innerAmount']; oa = rf['outerAmount']
    ba = abs(be['amount']); bo = F(be['opacity'])
    pc = 0x13c
    c = None
    while True:
        if pc == 0x13c:
            if Cmp(d6, 0.0).ge: pc = 0x1b4; continue
            if Cmp(d5, 0.0).ge: pc = 0x1bc; continue
            if Cmp(d4, 0.0).ge: pc = 0x1c4; continue
            if Cmp(d2, 0.0).ge: pc = 0x1cc; continue
            if Cmp(d3, 0.0).ge: pc = 0x1d4; continue
            d2 = ia; d4 = oa; c = Cmp(d1, 0.0); s1 = s_oo       # 0x240918170..7c
            if c.le: pc = 0x2cc; continue
            if Cmp(s1, 0.0).le: pc = 0x308; continue
            d1 = ba; s5 = bo                                    # 0x24091818c
            if Cmp(d2, 0.0).ge: pc = 0x390; continue
            if Cmp(d4, 0.0).lt: pc = 0x2f0; continue
            if Cmp(s5, 0.0).gt: pc = 0x3e4; continue
            pc = 0x428; continue
        if pc == 0x1b4:
            d5 = d5 if Cmp(d6, d5).ls else d6; pc = 0x1bc; continue
        if pc == 0x1bc:
            d4 = d4 if Cmp(d5, d4).ls else d5; pc = 0x1c4; continue
        if pc == 0x1c4:
            d2 = d2 if Cmp(d4, d2).ls else d4; pc = 0x1cc; continue
        if pc == 0x1cc:
            d3 = d3 if Cmp(d2, d3).ls else d2; pc = 0x1d4; continue
        if pc == 0x1d4:
            if Cmp(d1, 0.0).le: pc = 0x20c; continue
            s1 = s_oo
            if Cmp(s1, 0.0).gt: pc = 0x220; continue
            d2 = oa; d1 = ia; d4 = 0.0; d2 = d2 * d4          # 0x2409181e8..f4
            if Cmp(d1, 0.0).lt: pc = 0x230; continue
            pc = 0x200; continue
        if pc == 0x200:
            d2 = d2 if Cmp(d1, d2).ls else d1; pc = 0x268; continue
        if pc == 0x20c:
            d2 = 0.0; d3 = d3 * d2; s1 = s_oo
            if Cmp(s1, 0.0).le: pc = 0x2b4; continue
            pc = 0x220; continue
        if pc == 0x220:
            d1 = ia; d2 = oa
            if Cmp(d1, 0.0).ge: pc = 0x200; continue
            pc = 0x230; continue
        if pc == 0x230:
            if Cmp(d2, 0.0).ge: pc = 0x268; continue
            d1 = ba; s4 = bo                                    # 0x240918238
            d0 = d3 if Cmp(d0, d3).ls else d0
            d2 = 0.0; d3 = 0.0
            d5 = d1 * d3
            c = Cmp(s4, 0.0)
            d3 = d0                                            # fcsel d3, d0, d0, gt
            d1 = d1 if c.gt else d5
            pc = 0x28c; continue
        if pc == 0x268:
            d1 = ba; s4 = bo
            if not Cmp(s4, 0.0).gt:
                d4 = 0.0; d1 = d1 * d4
            pc = 0x284; continue
        if pc == 0x284:
            c = Cmp(d0, d3); pc = 0x288; continue
        if pc == 0x288:
            d3 = d3 if c.ls else d0; pc = 0x28c; continue
        if pc == 0x28c:
            d4 = d2 if Cmp(d3, d2).ls else d3; pc = 0x294; continue
        if pc == 0x294:
            d0 = d1 if Cmp(d4, d1).ls else d4
            return d0
        if pc == 0x2b4:
            d4 = oa; d1 = ia; d2 = d4 * d2
            if Cmp(d1, 0.0).lt: pc = 0x230; continue
            pc = 0x200; continue
        if pc == 0x2cc:
            if Cmp(s1, 0.0).le: pc = 0x34c; continue
            d1 = ba; s5 = bo
            if Cmp(d2, 0.0).ge: pc = 0x390; continue
            if Cmp(d4, 0.0).ge: pc = 0x414; continue
            pc = 0x2f0; continue
        if pc == 0x2f0:
            c = Cmp(d0, 0.0); d2 = 0.0
            d0 = d2 if c.ls else d0
            d4 = d1 * d2
            c = Cmp(s5, 0.0); pc = 0x340; continue
        if pc == 0x308:
            d1 = 0.0; d4 = d4 * d1; d1 = ba; s3 = bo
            if Cmp(d2, 0.0).ge: pc = 0x3a8; continue
            if Cmp(d4, 0.0).ge: pc = 0x3c4; continue
            c = Cmp(d0, 0.0); d2 = 0.0
            d0 = d2 if c.ls else d0
            d4 = d1 * d2
            c = Cmp(s3, 0.0); pc = 0x340; continue
        if pc == 0x340:
            d3 = d0
            d1 = d1 if c.gt else d4
            pc = 0x28c; continue
        if pc == 0x34c:
            d1 = 0.0; d4 = d4 * d1; d1 = ba; s3 = bo
            if Cmp(d2, 0.0).ge: pc = 0x3a8; continue
            if Cmp(d4, 0.0).ge: pc = 0x3c4; continue
            if Cmp(s3, 0.0).le: pc = 0x478; continue
            d3 = 0.0; c = Cmp(d0, 0.0); d2 = 0.0; d4 = d0
            pc = 0x28c if c.ls else 0x294; continue
        if pc == 0x390:
            d3 = 0.0
            if Cmp(d2, d4).ls: pc = 0x3d0; continue
            if Cmp(s5, 0.0).gt: pc = 0x284; continue
            pc = 0x448; continue
        if pc == 0x3a8:
            if Cmp(d2, d4).ls: pc = 0x3dc; continue
            if Cmp(s3, 0.0).le: pc = 0x444; continue
            c = Cmp(d0, 0.0); d3 = 0.0; pc = 0x288; continue
        if pc == 0x3c4:
            if Cmp(s3, 0.0).gt: pc = 0x3e4; continue
            pc = 0x428; continue
        if pc == 0x3d0:
            if Cmp(s5, 0.0).gt: pc = 0x420; continue
            pc = 0x3f8; continue
        if pc == 0x3dc:
            if Cmp(s3, 0.0).le: pc = 0x3f8; continue
            pc = 0x3e4; continue
        if pc == 0x3e4:
            c = Cmp(d0, 0.0); d2 = 0.0
            d3 = d2 if c.ls else d0
            d2 = d4
            pc = 0x28c; continue
        if pc == 0x3f8:
            d2 = 0.0; d1 = d1 * d2
            if Cmp(d0, 0.0).ls: pc = 0x460; continue
            d3 = d0; d2 = d4; pc = 0x28c; continue
        if pc == 0x414:
            d3 = 0.0
            if Cmp(s5, 0.0).le: pc = 0x428; continue
            pc = 0x420; continue
        if pc == 0x420:
            d2 = d4; pc = 0x284; continue
        if pc == 0x428:
            d2 = 0.0; d1 = d1 * d2; c = Cmp(d0, 0.0); d3 = d0; d2 = d4
            pc = 0x28c if c.hi else 0x294; continue
        if pc == 0x444:
            d3 = 0.0; pc = 0x448; continue
        if pc == 0x448:
            d1 = d1 * d3; c = Cmp(d0, 0.0); d3 = d0; d4 = d2
            pc = 0x28c if c.hi else 0x294; continue
        if pc == 0x460:
            if Cmp(d4, 0.0).ge: pc = 0x294; continue
            c = Cmp(d1, 0.0)
            return d1 if c.ge else 0.0
        if pc == 0x478:
            d2 = 0.0; d1 = d1 * d2; c = Cmp(d0, 0.0)
            d3 = d2 if c.ls else d0
            pc = 0x28c; continue
        raise AssertionError(hex(pc))


# ----------------------------------------------------------------------------------------------------------------------
# Output-SDF distance range sub_24093bb30 (x20 = Parameters) -> (lower, upper)   (CASDFOutputEffect)
# ----------------------------------------------------------------------------------------------------------------------
def _shadow_range(sh):
    """sub_24093ccd0 (x20 = Shadow)."""
    d8 = -sh['inset']
    d9 = d8 - abs(sh['height'])
    assert not Cmp(d9, d8).hi                                   # brk #1
    d10 = sh['shadowRadius']
    if Cmp(d10, 0.0).le:
        return d9, d8
    d0 = d10 * shadow_extent_factor(sh['opacity'])
    assert not Cmp(d0, 0.0).lt
    d2 = d0 + 0.0
    d9 = 0.0 if Cmp(d9, 0.0).gt else d9
    d8 = d2 if Cmp(d0, d8).ge else d8
    return d9, d8


def _blur_range(bl):
    """sub_24093cd60 (x20 = Blur) -> (lo, hi) or None."""
    d0, d1 = bl['distances'][0], bl['distances'][1]
    d2, d3 = bl['distances'][3], bl['distances'][4]
    s4, s5, s6, s7 = F(bl['opacities'][0]), F(bl['opacities'][1]), F(bl['opacities'][3]), F(bl['opacities'][4])
    d4 = d1 if (Cmp(d0, d1).mi and Cmp(s4, s5).eq) else d0     # fcmp; fccmp s4,s5,#0,mi; fcsel eq
    d1n = d2 if (Cmp(d2, d3).mi and Cmp(s6, s7).eq) else d3
    c = Cmp(d1n, d4)
    d1n = d3 if c.ls else d1n
    d0 = d0 if c.ls else d4
    if Cmp(d0, d1n).pl:
        return None
    d1n = d1n + 1.0
    assert not Cmp(d0, d1n).hi
    return d0, d1n


def _refraction_range(rf):
    """sub_24093cdd0 (x20 = Refraction)."""
    d0 = abs(rf['innerHeight']); d1 = abs(rf['outerHeight'])
    d0 = d1 if Cmp(d1, d0).gt else d0
    assert not Cmp(d0, 0.0).lt
    d0 = -d0
    if Cmp(F(rf['outerOpacity']), 0.0).eq:
        return d0, 0.0
    d2, d3 = rf['outerDistances']
    if Cmp(d2, d3).hi:
        return d0, 0.0
    d1 = d3 + 1.0
    assert not Cmp(d2, d1).hi
    d0 = d2 if Cmp(d2, d0).mi else d0
    d1 = d1 if Cmp(d1, 0.0).ge else 0.0
    return d0, d1


def _bleed_range(be):
    """sub_24093ce4c (x20 = (amount, height, ..., distances @+0x1c/+0x20)): float distances, s3 + 1.0f in float32."""
    d0 = be['height']
    assert d0 == d0
    d0 = -abs(d0)
    s2, s3 = F(be['distances'][0]), F(be['distances'][1])
    if Cmp(s2, s3).pl:
        return d0, 0.0
    s1 = F(s3 + F(1.0))
    assert not Cmp(s2, s1).hi
    d3 = float(s1); d2 = float(s2)
    d0 = d2 if Cmp(d2, d0).mi else d0
    d1 = d3 if Cmp(s1, 0.0).ge else 0.0
    return d0, d1


def sdf_output_range(params):
    """sub_24093bb30: start (0, 0), extend by shadow / blur / refraction / edge bleed / face (see inline addresses)."""
    d8 = 0.0; d9 = 0.0
    sh = params.get('shadow')
    if sh is not None and not Cmp(F(sh['opacity']), 0.0).eq:  # 0x24093bbe4 fcmp s0 (opacity), b.eq skip
        lo, hi = _shadow_range(sh)
        d9 = fminnm(lo, 0.0)                                    # 0x24093bc00
        d8 = hi if Cmp(hi, 0.0).ge else 0.0                     # 0x24093bc08
    bl = params.get('blur')
    if bl is not None and not Cmp(F(bl['opacity']), 0.0).eq and not Cmp(bl['radius'], 0.0).eq:   # 0x24093bdb4..c8
        r = _blur_range(bl)
        if r is not None:
            d9 = r[0] if Cmp(d9, r[0]).gt else d9               # 0x24093be00
            d8 = r[1] if Cmp(d8, r[1]).ls else d8
    rf = params.get('refraction')
    if rf is not None:                                          # 0x24093bc20..64
        outer = rf['outerAmount'] != 0 and rf['outerHeight'] != 0 and F(rf['outerOpacity']) != 0
        inner = rf['innerHeight'] != 0 and rf['innerAmount'] != 0
        if inner or outer:
            lo, hi = _refraction_range(rf)
            d9 = lo if Cmp(lo, d9).mi else d9
            d8 = hi if Cmp(d8, hi).ls else d8
    be = params.get('edgeBleed')
    if be is not None and not Cmp(F(be['opacity']), 0.0).eq and not Cmp(be['amount'], 0.0).eq \
            and not Cmp(be['height'], 0.0).eq:                  # 0x24093bc98..cc
        lo, hi = _bleed_range(be)
        d9 = lo if Cmp(lo, d9).mi else d9
        d8 = hi if Cmp(d8, hi).ls else d8
    fc = params.get('faceEffects')
    if fc is not None and not Cmp(F(fc['opacity']), 0.0).eq:   # 0x24093bd5c..70
        d9 = -1.0 if Cmp(d9, -1.0).gt else d9
        d8 = 1.0 if Cmp(d8, 1.0).ls else d8
    return d9, d8


# ----------------------------------------------------------------------------------------------------------------------
# Highlight layer: sub_240920144 (GlassKeyFillHighlight path) and its group-layer blend matrix.
# ----------------------------------------------------------------------------------------------------------------------
PI = 3.141592653589793                                        # 0x400921fb54442d18


def highlight_base_angle(design_idiom, focus_offset=(0.0, 0.0)):
    """sub_240920144 0x2409205ac..0x2409205fc: designIdiom (env __Key_designIdiom, conformance @0x2409ba004) == 4
    -> -pi/6 (0xbfe0c152382d7365) else -pi/4 (0xbfe921fb54442d18); then sub_240920058(angle, focus.x, focus.y)."""
    a = -0.5235987755982988 if design_idiom == 4 else -0.7853981633974483
    fx, fy = focus_offset
    deg = a * 57.29577951308232                                # 0x404ca5dc1a63c1f8
    t = (fx * (45.0 - deg)) if Cmp(fx, 0.0).gt else -(fx * (-45.0 - deg))
    scale = fy * 0.3 + 1.0                                     # 0x3fd3333333333333
    t = t * 0.017453292519943295                               # 0x3f91df46a2529d39
    a = t + a                                                  # Angle(t) + Angle(a): fadd d0, d9, d0 (t first)
    return scale * a                                           # fmul d0, d10, d0


def highlight(params, flags, design_idiom=0, focus_offset=(0.0, 0.0), pixel_length=0.5):
    """sub_240920144(x0 ctx, x2 = flags, x3 = &params.highlights, w4 = (flags & 0x820) == 0x800, x5/x6 = focus, w7 = 0),
    called from the layer builder at 0x240925908.  Returns the hl layer values, or None when the path is not the
    GlassKeyFillHighlight one (other paths are not transcribed)."""
    hl = params.get('highlights')
    if hl is None:
        return None
    applies_display_angle = ((flags & 0x820) == 0x800)         # 0x2409258e0..f0
    d11 = 0.0
    if not applies_display_angle:                              # tbnz w20,#0 at 0x240920560
        d11 = highlight_base_angle(design_idiom, focus_offset) # w7 == 0 -> sub_240920058 is applied
    key, fill = hl['key'], hl['fill']
    out = {}
    if (flags >> 23) & 1:                                      # tbnz w8,#0x17 at 0x24092064c -> stroke path 0x240920948
        # stroke(inset: 0, color: Color.Resolved(1,1,1, key.opacity), lineWidth: env.pixelLength) (0x2409209c4..0x240920a40)
        # SwiftUICore renders it as CASDFGradientEffect (updateSDFEffects 0x22e279e08..0x22e27a080):
        #   colors [clear, c, c]; distances [-inset - w/2 - 1, -inset - w/2, w/2 - inset] with w = max(lineWidth, 0)
        lw = pixel_length
        w2 = (lw if Cmp(lw, 0.0).ge else 0.0) * 0.5
        inset = 0.0
        d8 = -inset - w2
        out['effect.class'] = 'CASDFGradientEffect'
        out['effect.colors'] = ((0.0, 0.0, 0.0, 0.0, 'kCGColorSpaceExtendedSRGB'),
                                cgcolor((1.0, 1.0, 1.0, key['opacity'])), cgcolor((1.0, 1.0, 1.0, key['opacity'])))
        out['effect.distances'] = (d8 + -1.0, d8, w2 - inset)
        out['effect.interpolations'] = None
        out['effect.premultiplied'] = 0
        out['effectOffset'] = inset
    else:
        same_ycc = (key['ycc'] == fill['ycc'])                 # sub_240943f00
        if not same_ycc or key['curvature'] != fill['curvature']:   # 0x2409206f4..fc -> glassHighlight_v2 path
            return None                                        # (two glassHighlight_v2 layers: not transcribed)
        white = (1.0, 1.0, 1.0)                                # Color.Resolved(colorSpace 0x28fa00038, 1,1,1,1) 0x240920644
        out['effect.class'] = 'CASDFKeyFillHighlightEffect'
        out['effectOffset'] = float(hl['inset'])               # inset.setter 0x240920718 -> setEffectOffset 0x22e279d04
        out['effect.global'] = int(applies_display_angle)      # appliesDisplayAngle -> setGlobal: 0x22e279d1c
        out['effect.curvature'] = float(key['curvature'])      # curvature.setter 0x24092072c
        out['effect.keyColor'] = cgcolor((white[0], white[1], white[2], key['opacity']))   # 0x240920730..58
        out['effect.keyAngle'] = key['offset'] + d11           # 0x240920760..88 (Angle(key.offset) + Angle(d11))
        out['effect.keyHeight'] = float(key['height'])         # 0x240920790
        out['effect.keySpread'] = float(key['spread'])         # 0x240920798
        out['effect.keyAmount'] = float(key['amount'])         # 0x2409207a0
        out['effect.fillColor'] = cgcolor((white[0], white[1], white[2], fill['opacity']))  # 0x2409207a4..c4
        out['effect.fillAngle'] = fill['offset'] + (PI + d11)  # 0x2409207c8..0x24092082c
        out['effect.fillHeight'] = float(fill['height'])       # 0x240920834
        out['effect.fillSpread'] = float(fill['spread'])       # 0x24092083c
        out['effect.fillAmount'] = float(fill['amount'])       # 0x240920844
        # CASDFKeyFillHighlightEffect scale/offset properties are never set (SwiftUICore 0x22e279d04..0x22e279dd4):
        out.update({'effect.fillSpreadScale': 1, 'effect.keyHeightScale': 1, 'effect.fillHeightScale': 1,
                    'effect.keyHeightOffset': 0, 'effect.keySpreadScale': 1, 'effect.fillHeightOffset': 0,
                    'effect.keySpreadOffset': 0, 'effect.fillSpreadOffset': 0})
    # group layer: gain = highlights.hdr (0x2409208b0), blend = vibrant colour matrix (0x240921648),
    # maxColorComponent = fmaxnm(hdr, 1) (0x240921650), opacity = 0 when |key.opacity| < 0x39b504f3 (0x240921658..7c)
    kycc = key['ycc']
    M = ycc_matrix(IDENT, 1, kycc['black'], kycc['white'], kycc['saturation'])   # 0x240920910 (w0 = 1, d3 = 0)
    if kycc['normalFill'] is not None: M = fill_normal(M, kycc['normalFill'])     # 0x2409214c8
    if kycc['dodgeFill'] is not None: M = fill_dodge(M, kycc['dodgeFill'])        # 0x240921548
    if kycc['burnFill'] is not None: M = fill_burn(M, kycc['burnFill'])           # 0x2409215c0
    M = quantize_matrix(M)                                      # sub_240995c90 at 0x2409215fc
    out['filter.vibrantColorMatrix.inputColorMatrix'] = tuple(float(v) for v in M)
    out['filter.vibrantColorMatrix.inputClamp'] = float(F(fmaxnm(F(hl['hdr']), 1.0)))
    out['opacity'] = 0.0 if abs(F(key['opacity'])) < F(0.00034526698) else 1.0
    out['_gain'] = float(F(hl['hdr']))
    return out


# ----------------------------------------------------------------------------------------------------------------------
# Recipe optimisation (layer builder 0x240923630..0x240923698): ResolvedRecipe.optimizationLevel (byte @0x419, metadata
# field offset [x21+0x20]) != 0 -> copy (sub_2409274f8), lossy (== 2): sub_240985acc, then lossless: sub_240985e50.
# ----------------------------------------------------------------------------------------------------------------------
import copy as _copy


def _zero_ycc():
    return {'black': 0.0, 'white': 0.0, 'saturation': 0.0, 'normalFill': None, 'dodgeFill': None, 'burnFill': None}


def optimize_lossy(p, layers):
    """sub_240985acc (x20 = recipe) -- only when (layers & 0x5f) != 0 (0x240985ae8..f4)."""
    if not (layers & 0x5f):
        return
    rf = p.get('refraction')                                    # 0x240985af8..0x240985b64
    d0, d1, op = (rf['outerDistances'][0], rf['outerDistances'][1], rf['outerOpacity']) if rf else (0.0, 0.0, 0.0)
    allzero = Cmp(d0, 0.0).eq and Cmp(d1, 0.0).eq and Cmp(F(op), 0.0).eq
    if allzero:
        p['refraction'] = None                                  # tag byte 0x134 = allzero
    else:
        p['refraction'] = {'innerHeight': 0.0, 'innerAmount': 0.0, 'outerHeight': 0.0, 'outerAmount': 0.0,
                           'outerDistances': (d0, d1), 'outerOpacity': op}
    be = p.get('edgeBleed')                                     # 0x240985b68..0x240985c50 (edgeBleed setter sub_24093b548)
    if be is None:
        be = {'amount': 0.0, 'height': 0.0, 'blurRadius': 0.0, 'opacity': 0.0, 'distances': (0.0, 0.0),
              'ycc': _zero_ycc(), 'useDarkenBlending': 0}
    be = dict(be); be['amount'] = 0.0; be['height'] = 0.0
    p['edgeBleed'] = be
    sh = p.get('shadow')                                        # 0x240985c54..0x240985da0 (shadow setter sub_24093b8e8)
    if sh is None:
        sh = {'offset': (0.0, 0.0), 'amount': 0.0, 'height': 0.0, 'inset': 0.0, 'blurRadius': 0.0, 'shadowRadius': 0.0,
              'ycc': _zero_ycc(), 'opacity': 0.0, 'vibrancyContribution': 0.0}
    sh = dict(sh); sh['vibrancyContribution'] = 0.0             # str xzr, [x21, #0xd0]
    p['shadow'] = sh
    bl = p.get('blur')                                          # 0x240985da4..0x240985e34 (blur setter sub_24093b614 x2)
    radius, opacity = (bl['radius'], bl['opacity']) if bl else (0.0, 0.0)
    p['blur'] = {'radius': radius, 'distances': (0.0,) * 5, 'opacities': (1.0,) * 5, 'opacity': opacity}


def optimize_lossless(p, layers):
    """sub_240985e50 (x20 = recipe) -> layers with bits of inactive effects cleared."""
    sh = p.get('shadow')
    if (sh is None or Cmp(F(sh['opacity']), 0.0).eq) and (layers & 0x2001):
        layers &= ~0x2001
    bl = p.get('blur')
    if (bl is None or Cmp(F(bl['opacity']), 0.0).eq or Cmp(bl['radius'], 0.0).eq) and (layers & 0x2):
        layers &= ~0x2
    fc = p.get('faceEffects')
    if (fc is None or Cmp(F(fc['opacity']), 0.0).eq) and (layers & 0x4):
        layers &= ~0x4
    rf = p.get('refraction')
    active = False
    if rf is not None:
        inactive_inner = True
        if not Cmp(rf['innerHeight'], 0.0).eq:
            inactive_inner = Cmp(rf['innerAmount'], 0.0).eq
        active = (not inactive_inner) or (not Cmp(F(rf['outerOpacity']), 0.0).eq and not Cmp(rf['outerHeight'], 0.0).eq
                                          and not Cmp(rf['outerAmount'], 0.0).eq)
    if not active and (layers & 0x18):
        layers &= ~0x18
    be = p.get('edgeBleed')
    if (be is None or Cmp(F(be['opacity']), 0.0).eq or Cmp(be['amount'], 0.0).eq or Cmp(be['height'], 0.0).eq) \
            and (layers & 0x40):
        layers &= ~0x40
    hl = p.get('highlights')
    if (hl is None or (Cmp(F(hl['key']['opacity']), 0.0).eq and Cmp(F(hl['fill']['opacity']), 0.0).eq)) and (layers & 0x200):
        layers &= ~0x200
    return layers


def optimize(params, layers, level):
    p = _copy.deepcopy(params)
    if level == 2:
        optimize_lossy(p, layers)
    if level != 0:
        layers = optimize_lossless(p, layers)
    return p, layers


# ----------------------------------------------------------------------------------------------------------------------
# Element ovalization (layer builder 0x240925a04..0x240925a34) -> CASDFElementLayer.gradientOvalization
# ----------------------------------------------------------------------------------------------------------------------
def ovalization(params, flags):
    """Skipped when flags bit 17 (tbnz w8,#0x11): the SDFLayer default (0) is kept.  Otherwise
    0 if edgeBleed is nil (useDarkenBlending byte == 2) else (0.5 if edgeBleed.opacity > 0 else 0)."""
    if (flags >> 17) & 1:
        return 0.0
    be = params.get('edgeBleed')
    if be is None:
        return 0.0
    return 0.5 if Cmp(F(be['opacity']), 0.0).gt else 0.0


# ----------------------------------------------------------------------------------------------------------------------
# Face (content foreground) vibrant colour matrix: sub_24097e608 -> sub_24092d91c -> Material.ForegroundStyle.colorMatrix
# ----------------------------------------------------------------------------------------------------------------------
def rgb_to_hsl(r, g, b):
    """sub_240995400 (inputs through Color.Resolved.red/green/blue getters): returns (hue Angle (double), s, l)."""
    s9, s10, s0 = srgb_encode(r), srgb_encode(g), srgb_encode(b)
    s1 = s10 if Cmp(s10, s9).mi else s9
    s5 = s0 if Cmp(s0, s1).mi else s1                          # min
    s1 = s10 if Cmp(s9, s10).ls else s9
    s3 = s0 if Cmp(s1, s0).ls else s1                          # max
    s6 = F(s3 + s5)
    s2 = F(s6 * F(0.5))                                        # lightness
    s4 = F(abs(F(s3 - s5)))                                    # fabd
    s1 = F(0); hue = F(0)
    if not Cmp(s4, F(0.00034526698)).mi:                      # 0x39b504f3
        s4 = F(s3 - s5)
        den = F(F(F(2) - s3) - s5) if Cmp(s2, F(0.5)).gt else s6
        s1 = F(s4 / den)
        if s3 == s9:
            base = F(6) if Cmp(s10, s0).mi else F(0)
            hue = F(base + F(F(s10 - s0) / s4))
        elif s3 == s10:
            hue = F(F(F(s0 - s9) / s4) + F(2))
        else:
            hue = F(F(F(s9 - s10) / s4) + F(4))
    h = float(F(hue * F(60.0))) * 0.017453292519943295
    return h, s1, s2


# Captured inputs of the resolveAdaptiveColor witness (runtime trace forkA/cap/sdt_A_face_*.jsonl, breakpoint 0x24097e608):
#   color (Color.Resolved, linear) passed by SwiftUICore AdaptiveColorProvider.apply(color:to:) (0x22e5acb70) ->
#   MaterialProvider.apply(color:to:) (0x22e5a62e4); self = GlassMaterialProvider.ResolvedStyleProvider
#   {colorScheme @0, tintRecipe (6 bytes) @4 = .adaptiveColor (byte 5 = 0x25), styleFlags}.
FOREGROUND_DEFAULT = {
    0: {'color': (0.0, 0.0, 0.0, 0.0), 'colorScheme': 0, 'tintKind': 0x25},                    # light (Aqua)
    1: {'color': (1.000000238418579, 1.000000238418579, 1.000000238418579, 0.0), 'colorScheme': 1, 'tintKind': 0x25},  # dark
}


# AppKit GlassInteractionFill.resolve (0x185095c14..dd8) switches on the
# InteractionState, chooses Double 0/.05/.1, then returns
# Color.primary._settingOpacity(chosen)._adaptive. Its ShapeStyle conformance is
# identified in evidence/appkit_swift_cache.txt; the body and import targets are
# preserved in evidence/appkit_interaction_fill.txt and stubs_appkit.txt.
INTERACTION_ALPHA = {0: 0.0, 1: 0.10000000149011612, 2: 0.05000000074505806}


def hsl_color(hue, sat, light, alpha):
    """sub_240994f6c(d0 = hue Angle, s1 = saturation, s2 = lightness, s3 = opacity) -> Color.Resolved(colorSpace: .sRGB
    (GOT 0x28fa00038 = Color.RGBColorSpace.sRGB, runtime B_gotname), red, green, blue, opacity) (0x240995138).
    Uses the independently extracted tint helper for both chromatic and achromatic
    branches (same source address and arithmetic), then preserves alpha."""
    from .lg_tintmatrix import hsl_to_linear
    return (*map(F, hsl_to_linear(float(hue), float(F(sat)), float(F(light)))), F(alpha))


def two_colour_remap(M, A, B):
    """sub_240996ba4(x20 = M, s0..s3 = colour A (white end), s4..s7 = colour B (black end)) -> N * M with
    N = diag(range_r, range_g, range_b, 1) + offsets (black_r, black_g, black_b, 0) (rows at sp+0x88..0xd4, row 3 from
    0x2409b3460 = (0, 0, 0, 1)) and ._ColorMatrix.* (0x240996d40, x0 = N, x1 = M).  Per channel (getters = sRGB):
        black = F(F((1 - aB) * 0) + F(aB' * cB)),  aB' = F(1 - F(1 - aB))          (0x240996c10..0x240996c28)
        white = F(F(1 - aA) + F(aA' * cA)),         aA' = F(1 - F(1 - aA))          (0x240996c30..0x240996c40)
        range = F(white - black)"""
    one = F(1)
    s2 = F(one - F(B[3])); s3 = F(one - s2)
    s9 = F(s2 * F(0))                                         # fmul s9, s2, s3 after movi v3, #0 (0x240996c20/24)
    s13 = F(one - F(A[3])); s14 = F(one - s13)
    rows = []
    for ch in range(3):
        cA = srgb_encode(A[ch]); cB = srgb_encode(B[ch])       # Color.Resolved.red/green/blue getters
        black = F(s9 + F(s3 * cB))
        white = F(s13 + F(s14 * cA))
        rows.append((F(white - black), black))
    N = [rows[0][0], F(0), F(0), F(0), rows[0][1],
         F(0), rows[1][0], F(0), F(0), rows[1][1],
         F(0), F(0), rows[2][0], F(0), rows[2][1],
         F(0), F(0), F(0), F(1), F(0)]
    return cm_mul(N, M)


def face_vcm(foreground):
    """MaterialProvider.resolveAdaptiveColor witness 0x24097e608 -> full matrix dispatch 0x24092d91c."""
    from .material_color import matrix
    return tuple(matrix(foreground['color'], foreground.get('colorScheme', 0), 0,
                        foreground.get('tintKind', 0x25), opacity=1.0))


# ----------------------------------------------------------------------------------------------------------------------
# Content lensing (layers bit 5 with ResolvedRecipe.contentEffect == 2): sub_24091c630 simple path (0x24091cbe8..0x24091d5fc)
# ----------------------------------------------------------------------------------------------------------------------
def decode_lensing(p):
    """Parameters.Lensing (48 bytes @params+0x338, nil tag @+0x30 = 0x368): floats refraction (height, amount, offset)
    @0/4/8, aberration (height, amount, offset) @0xc/0x10/0x14, aberrationAngle (Double) @0x18, edgeDistances @0x20/0x24,
    edgeOpacities @0x28/0x2c (loads at 0x24091cad4..0x24091caf0).  A nil lensing reads as zeros (0x24091caa4..cd0)."""
    ln = p.get('lensing')
    if ln is None:
        return {'refraction': (0.0, 0.0, 0.0), 'aberration': (0.0, 0.0, 0.0), 'angle': 0.0,
                'edgeDistances': (0.0, 0.0), 'edgeOpacities': (0.0, 0.0)}
    b = bytes.fromhex(ln['raw'])
    f = struct.unpack_from('<6f', b, 0)
    return {'refraction': f[0:3], 'aberration': f[3:6], 'angle': struct.unpack_from('<d', b, 0x18)[0],
            'edgeDistances': struct.unpack_from('<2f', b, 0x20), 'edgeOpacities': struct.unpack_from('<2f', b, 0x28)}


def lens_sdf_range(L):
    """sub_24093c068 (x20 = lens struct): float32 arithmetic, result widened to double (fcvt at 0x24093c0e0/e4)."""
    hr, orf = F(L['refraction'][0]), F(L['refraction'][2])
    ha, oa = F(L['aberration'][0]), F(L['aberration'][2])
    s4 = F(-orf); s0 = F(s4 - F(abs(hr)))
    s0 = F(-1.0) if Cmp(s0, -1.0).gt else s0
    s1 = F(1.0) if Cmp(orf, -1.0).ge else s4
    assert not Cmp(s0, s1).hi
    s6 = F(-oa); t = F(s6 - F(abs(ha)))
    t = F(-1.0) if Cmp(t, -1.0).gt else t
    u = F(1.0) if Cmp(oa, -1.0).ge else s6
    assert not Cmp(t, u).hi
    lo = t if Cmp(t, s0).mi else s0
    hi = u if Cmp(s1, u).ls else s1
    assert not Cmp(lo, hi).hi
    return float(lo), float(hi)


def glass_foreground_inputs(L, sublayer_name='@0'):
    """ForegroundFilter {layerIndex, lensing} CAFilterProvider.resolve witness sub_24091c5bc -> sub_24091c2f0:
    CAFilter(type: glassForeground) + setValue:forKey: (keys resolved at runtime from the DesignLibrary GOT slots
    0x28f9f9160..0x28f9f9258 with forkA/A_gotnames.m).  inputRefractionAngle is never set (CA default)."""
    f32 = lambda v: float(F(v))
    return {'inputSourceSublayerName': sublayer_name,                 # 0x24091c35c / GOT 0x28f9f9258
            'inputRefractionHeight': f32(L['refraction'][0]),          # [x21+0x08] -> GOT 0x28f9f9240
            'inputRefractionAmount': f32(L['refraction'][1]),          # [x21+0x0c] -> 0x28f9f9238
            'inputRefractionOffset': f32(L['refraction'][2]),          # [x21+0x10] -> 0x28f9f9248
            'inputAberrationHeight': f32(L['aberration'][0]),          # [x21+0x14] -> 0x28f9f9170
            'inputAberrationAmount': f32(L['aberration'][1]),          # [x21+0x18] -> 0x28f9f9160
            'inputAberrationOffset': f32(L['aberration'][2]),          # [x21+0x1c] -> 0x28f9f9178
            'inputAberrationAngle': float(L['angle']),                 # [x21+0x20] (Double) -> 0x28f9f9168
            'inputEdgeStart': f32(L['edgeDistances'][0]),              # [x21+0x28] -> 0x28f9f91e8
            'inputEdgeEnd': f32(L['edgeDistances'][1]),                # [x21+0x2c] -> 0x28f9f91d0
            'inputEdgeOpacityStart': f32(L['edgeOpacities'][0]),       # [x21+0x30] -> 0x28f9f91e0
            'inputEdgeOpacityEnd': f32(L['edgeOpacities'][1]),         # [x21+0x34] -> 0x28f9f91d8
            'inputRefractionAngle': None}


# ----------------------------------------------------------------------------------------------------------------------
# Tree assembly: the model builds the CALayer subtree below the SwiftUI SDFLayer in the jdump.h JSON format and
# flattens it with tools/flatten.py (so every structural variant is flattened exactly like the dumps).
# ----------------------------------------------------------------------------------------------------------------------
import sys as _sys
from .flatten import flatten as _flatten                        # noqa: E402

PORTAL_CLASS = '_TtC7SwiftUIP33_05C1F5BE6EE7940FED05100EA822F7B314SDFPortalLayer'   # SwiftUICore SDFPortalLayer (0x22e27bb48)
WHITE = {'color': [1, 1, 1, 1], 'space': 'kCGColorSpaceExtendedSRGB'}


def _node(cls, name=None, bounds=(0, 0, 0, 0), **kw):
    """CALayer state as dumped; defaults = CALayer defaults (the SwiftUICore SDF code only sets anchorPoint (0,0),
    bounds/position (layoutSublayers 0x22e27b574/0x22e27b580), name and the properties listed per layer below)."""
    n = {'class': cls, 'name': name, 'bounds': list(bounds), 'position': [0, 0], 'anchor': [0, 0], 'opacity': 1,
         'hidden': False, 'masksToBounds': False, 'cornerRadius': 0, 'cornerCurve': 'circular', 'maskedCorners': 15,
         'contentsScale': 1, 'allowsGroupOpacity': False, 'zPosition': 0, 'kvc.continuousCorners': 0}
    n.update(kw)
    return n


def _cg(c):
    """flatten-style colour tuple -> jdump colour dict."""
    if c is None:
        return None
    return {'color': list(c[:4]), 'space': c[4]}


def _portal(hides, matches_pos=0, matches_tf=0):
    return {'matchesPosition': matches_pos, 'sourceLayerOpacityScale': 1, 'overrides': None, 'excludeSeparated': 0,
            'matchesOpacity': 0, 'hidesSourceLayerInOtherPortals': 0, 'hidesSourceLayer': hides, 'matchesTransform': matches_tf,
            'crossDisplay': 0, 'allowedInContextTransform': 0, 'allowsBackdropGroups': 0}


def _sdf_props(effect):
    return {'gaussianRadius': 0, 'effect': effect, 'effectOffset': effect.pop('_effectOffset', 0), 'mergeElements': 0,
            'smoothness': 0}


# ----------------------------------------------------------------------------------------------------------------------
# Groups for Layers bits 20 and 21 (layer builder sub_240922488, group section 0x240925044..0x2409252e8; fork F).
# Order of the groups after the backdrop: content group (bit 8: bit 5 -> lens path, else bit 20 -> sub_24091e210,
# else sub_24091d760), bit 20 -> sub_24091e7d0, bit 14 (inline 0x240925364), bit 22 -> sub_240926268,
# bit 21 -> sub_24095dcd8, bit 9 -> highlight, bit 15 (0x240925910).  Bits 14 / 15 / 22 are not transcribed.
# ----------------------------------------------------------------------------------------------------------------------
BACKDROP_DEFAULT_PROPS = {'captureOnly': 0, 'allowsSubstituteColor': 0, 'allowsFilteredLuma': 1, 'substituteColor': None,
                          'backdropRect': [0, 0, 0, 0], 'disablesOccludedBackdropBlurs': 0, 'ignoresOffscreenGroups': 0,
                          'groupNamespace': 'owningContext', 'tracksLumaWhileHidden': 0, 'bleedAmount': 0,
                          'lumaUpdateRate': 0.25, 'lumaSubrect': [0, 0, 0, 0], 'enabled': 1, 'usesGlobalGroupNamespace': 0,
                          'reducesCaptureBitDepth': 0, 'allowsInPlaceFiltering': 0, 'preallocatesScreenArea': 0, 'zoom': 0,
                          'groupName': None, 'disableFilterCache': 0, 'ignoresScreenClip': 0}


def edr_gain_filter():
    """GraphicsFilter.edrGainMultiply(offset:0,scale:1,isAdaptive:true,allowsGroup:false)."""
    return {'type':'edrGainMultiply','name':'edrGainMultiply','enabled':True,
            'inputs':{'inputAmount':0,'inputScale':1,'inputAdaptive':1,'inputAllowsGroup':0,
                      'inputStart':None,'inputEnd':None}}


def displacement_content_group(params, B, use_edr=False):
    """Content group with glass displacement, Layers bit 8 and bit 20 with bit 5 clear (0x240925054 tbnz w25,#20 ->
    sub_24091e210(P')):
      ccl = P'.controlContentLensing (@+0x370 height, +0x378 amount, +0x380 inset (Doubles), nil tag +0x388 -> zeros;
            fcsel at 0x24091e51c..0x24091e524)
      SDF = glassDisplacement(inset: ccl.inset, height: ccl.height, curvature: 1.0, angle: 0, maskInset: 0) (0x24091e5d0)
            as GroupLayer(blend: .mode(normal) (GOT 0x28fa00528, value 0), opacity: 1) (0x24091e620)
      filters = [edrGainMultiply only if sub_24096e604() (0x24091e494; false in every capture),
                 displacementMap(amount: ccl.amount, maskLayerIndex: 0) (0x24091e678)]
      group(type: .content (GOT 0x28fa00578), layers: [SDF], filters) as GroupLayer(.mode(normal), opacity 1.0) (0x24091e73c)
    SwiftUICore (updateSDFEffects 0x22e2795fc): CASDFGlassDisplacementEffect effectOffset = inset (0x22e27a1c4, no negation),
    height (0x22e27a1d0), curvature (0x22e27a1dc), angle (0x22e27a1e8), maskOffset = maskInset (0x22e27a1f4); the box
    field order (inset, height, curvature, angle, maskInset) is SDFLayer.glassDisplacement 0x22e5a3c4c..0x22e5a3c54."""
    ccl = params.get('controlContentLensing')
    h, amt, inset = (ccl['height'], ccl['amount'], ccl['inset']) if ccl is not None else (0.0, 0.0, 0.0)
    eff = {'class': 'CASDFGlassDisplacementEffect', 'height': float(h), 'curvature': 1.0, 'angle': 0.0,
           'maskOffset': 0.0, '_effectOffset': float(inset)}
    dsdf = _node('CASDFLayer', '@0', B, allowsGroupOpacity=True, props=_sdf_props(eff))
    dsdf['sublayers'] = [_node(PORTAL_CLASS, None, (0, 0, 0, 0), allowsGroupOpacity=True, props=_portal(0))]
    g = _node(PORTAL_CLASS, None, B, opacity=1.0, props=_portal(1))
    g['filters'] = [{'type': 'displacementMap', 'name': 'displacementMap', 'enabled': True,
                     'inputs': {'inputOffset': None, 'inputMaskImage': None, 'inputAmount': float(amt),
                                'inputSourceSublayerName': '@0'}}]
    if use_edr:
        g['filters'].insert(0,edr_gain_filter())
    g['sublayers'] = [dsdf]
    return g


def foreground_backdrop_group(params, B):
    """Layers bit 20 group (0x2409252d4 tbnz w25,#20 -> sub_24091e7d0(P')): a second backdrop carrying the lens.
      L = P'.lensing (@+0x338, 48 bytes, nil tag +0x368 -> zeros; 0x24091eb48..0x24091ebac)
      SDF = outputSDF(inset: 0, range: sub_24093c068(L)) (0x24091ec28) as GroupLayer(.mode(normal), opacity 1) (0x24091ec80)
      filters = [caFilter(ForegroundFilter(layerIndex: 0, lensing: L))] (0x24091ed70; resolve witness sub_24091c5bc ->
                 sub_24091c2f0 = glass_foreground_inputs; sdfBackdropMargin witness sub_24091c5c0 = 0.0 -> marginWidth 0)
      BackdropLayer.init() (SwiftUICore 0x22e5a3be0: scale 1, tracksLuminance false, captureOnly false,
      allowsWindowServerAware true, updateRate 0, inverseMeshed false); scale := P'.backdropScale (Float, 0x24091edf0);
      tracksLuminance := false (0x24091edfc)
      group(type: .backdropLayer(bd) (GOT 0x28fa00558), layers: [SDF], filters) as GroupLayer(.mode(normal), opacity 1)."""
    L = decode_lensing(params)
    lo, hi = lens_sdf_range(L)
    sdf = _node('CASDFLayer', '@0', B, allowsGroupOpacity=True,
                props=_sdf_props({'minimum': -10000, 'maximum': hi, 'class': 'CASDFOutputEffect'}))
    sdf['sublayers'] = [_node(PORTAL_CLASS, None, (0, 0, 0, 0), allowsGroupOpacity=True, props=_portal(0))]
    bd = dict(BACKDROP_DEFAULT_PROPS)
    bd.update({'scale': float(F(params['backdropScale'])), 'updateRate': 0.0, 'windowServerAware': 1, 'tracksLuma': 0,
               'inverseMeshed': 0, 'marginWidth': 0.0})
    bdl = _node('CABackdropLayer', None, B, props=bd)
    bdl['filters'] = [{'type': 'glassForeground', 'name': 'glassForeground', 'enabled': True,
                       'inputs': glass_foreground_inputs(L, '@0')}]
    bdl['sublayers'] = [sdf]
    return bdl


def radiosity_group(params, B, *, focus_offset=(0.0,0.0), use_edr=False, disable_focus=False):
    return _radiosity_group_candidate(params, B, focus_offset=focus_offset, use_edr=use_edr,
                                      disable_focus=disable_focus)


def _radiosity_group_candidate(params, B, *, focus_offset=(0.0,0.0), use_edr=False, disable_focus=False):
    """Layers bit22, sub_240926268 and sub_240926be0.

    The scaled backdrop contains a half-opacity displacement SDF and ordered
    Gaussian/displacement/saturation filters, then receives a knockout shadow
    mask. Group.margin 0x22dcc45d0 ignores Gaussian radius here and takes
    abs(displacement amount)+max(-maskInset-inset,0) for the displacement layer.
    """
    r = params.get('radiosity')
    height,amount,saturation,radius = (0.0,0.0,0.0,0.0) if r is None else (
        r['height'],r['amount'],r['saturation'],r['radius'])
    displacement = _sdf_layer({'class':'CASDFGlassDisplacementEffect','height':height,'curvature':1.0,
                                'angle':0.0,'maskOffset':0.0,'_effectOffset':-24.0},B,opacity=0.5,name='@0')
    props = dict(BACKDROP_DEFAULT_PROPS)
    props.update(scale=0.25,updateRate=0.0,windowServerAware=1,tracksLuma=0,allowsFilteredLuma=0,inverseMeshed=0,
                 marginWidth=abs(amount)+24.0)
    backdrop = _node('CABackdropLayer',None,B,props=props)
    backdrop['sublayers'] = [displacement]
    backdrop['filters'] = [
        {'type':'gaussianBlur','name':'gaussianBlur','enabled':True,
         'inputs':{'inputLinear':None,'inputQuality':None,'inputNormalizeEdges':0,
                   'inputIntermediateBitDepth':None,'inputDither':0,'inputRadius':radius,
                   'inputHardEdges':None,'inputBounds':None,'inputNormalizeEdgesTransparent':None}},
        {'type':'displacementMap','name':'displacementMap','enabled':True,
         'inputs':{'inputOffset':None,'inputMaskImage':None,'inputAmount':amount,'inputSourceSublayerName':'@0'}},
        {'type':'colorSaturate','name':'colorSaturate','enabled':True,'inputs':{'inputAmount':saturation}}]
    backdrop['mask'] = _sdf_layer({'class':'CASDFShadowEffect','radius':12.0,'offset':[0.0,14.0],
                                    'punchout':1,'invert':0,'color':_cg(cgcolor((0.0,0.0,0.0,1.0)))},B)
    group = _group_container([backdrop],B,'passThrough')
    filters = [edr_gain_filter()] if use_edr else []
    if not disable_focus:
        brightness = float(focus_offset[1])*0.05
        brightness = brightness if abs(brightness)>0.01 else 0.0
        filters.append({'type':'colorBrightness','name':'colorBrightness','enabled':True,
                         'inputs':{'inputAmount':brightness}})
    if filters: group['filters'] = filters
    return group


# sub_24095dcd8 constants: colours (Color.Resolved(colorSpace: .sRGB (GOT 0x28fa00038), 0, 0, 0, opacity)) at
# 0x24095deac / 0x24095dee4 / 0x24095df1c; distances = static [CGFloat] at 0x29bdf6610 (count 3: -3.5, -0.5, 0.0);
# interpolations = _swiftEmptyArrayStorage (GOT 0x28fa7a900)
GRADIENT_COLORS = ((0.0, 0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 1.0), (0.0, 0.0, 0.0, 1.0))
GRADIENT_DISTANCES = (-3.5, -0.5, 0.0)


def gradient_group(B):
    """Layers bit 21 group (0x2409252e0 tbnz w25,#21 -> sub_24095dcd8; takes no recipe input):
      SDF = gradient(colors: GRADIENT_COLORS, distances: GRADIENT_DISTANCES, interpolations: []) (0x24095df40)
      M = sub_240995c90(sub_240995554(I, 1, black -0.05 (0xbd4ccccd), white 0.8425 (0x3f57ae14), sat 1, hue 0),
                        eps 1e-12 (0x2b8cbccc), q 1e-4 (0x38d1b717))                          (0x24095dfcc / 0x24095dff0)
      GroupLayer(SDF, blend: .colorMatrix(M) (GOT 0x28fa00518), opacity: 1.0) (0x24095e054)
    SwiftUICore renders the .colorMatrix blend as a vibrantColorMatrix filter without clamp / backdropAware; the effect's
    premultiplied flag is not set by updateSDFEffects (CASDFGradientEffect default 1, as dumped)."""
    M = quantize_matrix(ycc_matrix(IDENT, 1, F(-0.05), F(0.8425), F(1.0)), F(1e-12), F(1e-4))
    eff = {'class': 'CASDFGradientEffect', 'colors': [_cg(cgcolor(c)) for c in GRADIENT_COLORS],
           'distances': list(GRADIENT_DISTANCES), 'interpolations': [], 'premultiplied': 1}
    g = _node('CASDFLayer', None, B, allowsGroupOpacity=True, opacity=1.0, props=_sdf_props(eff))
    g['filters'] = [{'type': 'vibrantColorMatrix', 'name': 'vibrantColorMatrix', 'enabled': True,
                     'inputs': {'inputBackdropAware': None, 'inputClampPreserveHue': None,
                                'inputColorMatrix': {'matrix': [float(v) for v in M]}, 'inputClamp': None}}]
    g['sublayers'] = [_node(PORTAL_CLASS, None, (0, 0, 0, 0), allowsGroupOpacity=True, props=_portal(0))]
    return g


# ----------------------------------------------------------------------------------------------------------------------
# Further groups of the layer builder sub_240922488 (fork H).  SwiftUI enum cases used below (GOT slots resolved at
# runtime with B_gotname): GroupType .scaledBackdrop 0x28fa00570, .backdropLayer 0x28fa00558, .passThrough 0x28fa00568,
# .compositing 0x28fa00560, .content 0x28fa00578; GroupLayer.Blend .mode(GraphicsContext.BlendMode) 0x28fa00528 (the
# payload is the CGBlendMode raw value stored before the enum tag, e.g. `mov w8,#0x1b; str w8,[x26]` at 0x240925490),
# .colorMatrix 0x28fa00518; Color.RGBColorSpace .sRGB 0x28fa00038, .sRGBLinear 0x28fa00030.
# SwiftUICore SDFLayer.updateSDFEffects: Blend.mode -> compositingFilter = RBBlendModeGetCompositingFilter(mode)
# (0x22e27a910..0x22e27a930); names as dumped: 0 -> none, 2 -> screenBlendMode, 26 -> plusD, 27 -> plusL.
# CA containers of groups: .passThrough -> CALayer allowsGroupOpacity NO, .compositing -> allowsGroupOpacity YES
# (updateSDFEffects 0x22e27ade8..0x22e27ae1c; values as dumped), children named '@' + index.
# ----------------------------------------------------------------------------------------------------------------------
BLEND_FILTER = {0: None, 2: 'screenBlendMode', 21: 'destOver', 22: 'destIn', 23: 'destOut', 26: 'plusD', 27: 'plusL'}
ELEMENT_SLOT = '__element_slot__'                             # replaced by _host_elements()
OWN_ELEMENT_SLOT = '__own_element_slot__'                      # shape-filtered tint gradient (0x24092875c)


def _fbits(u):
    return F(struct.unpack('<f', struct.pack('<I', u))[0])


def _sdf_layer(effect, B, opacity=1.0, blend=0, filters=None, name=None):
    """GroupLayer(SDFLayer(effect), blend: .mode(blend), opacity) rendered as one CASDFLayer (allowsGroupOpacity YES);
    the child is the shape slot (the element holder for the first SDF layer of the glass tree, else an SDFPortalLayer)."""
    kw = {'allowsGroupOpacity': True, 'opacity': opacity, 'props': _sdf_props(effect)}
    if BLEND_FILTER.get(blend) is not None:
        kw['compositingFilter'] = BLEND_FILTER[blend]
    n = _node('CASDFLayer', name, B, **kw)
    if filters:
        n['filters'] = filters
    n['sublayers'] = [{'class': ELEMENT_SLOT}]
    return n


def _group_container(children, B, group_type):
    """group(type:layers:filters: []) wrapped in GroupLayer(opacity 1): a CALayer holding the children ('@0', '@1', ...)."""
    g = _node('CALayer', None, B, allowsGroupOpacity=(group_type == 'compositing'))
    for k, c in enumerate(children):
        c['name'] = '@%d' % k
    g['sublayers'] = children
    return g


def _host_elements(glass, holder, element_portal):
    """The first CASDFLayer of the glass group (depth-first, in group order) hosts the shape elements; every later one
    portals them (SDFPortalLayer, hidesSourceLayer NO, zero bounds).  Dumps: the backdrop's SDF layer when there is a
    backdrop group (every regular/clear dump), the content-lens SDF layer of focusBorder (no backdrop bits in Layers
    0x5c320) - SwiftUICore SDFLayer.update adds the CASDFElementLayers to one holder (0x22e275920..0x22e275960)."""
    subsets = set()

    def walk(t):
        subs = t.get('sublayers') or []
        for k, c in enumerate(subs):
            slot = c.get('class')
            if slot in (ELEMENT_SLOT, OWN_ELEMENT_SLOT):
                mask = c.get('filterTags') if slot == OWN_ELEMENT_SLOT else 0
                # Shape filters compose as(parentMask|mask,
                # parentValue&~mask | mask&localValue),22e279350..370.
                # Root begins(0,0),22e277898..89c; tint local value is~0.
                # makeSDFSubset22e27b278..288 reuses EXACT(mask,value).
                key = (mask, mask) if mask is not None else object()
                if key in subsets:
                    subs[k] = _copy.deepcopy(element_portal)
                else:
                    subsets.add(key)
                    subs[k] = _copy.deepcopy(holder)
                    if mask is not None:
                        subs[k]['_shapeFilter'] = key
                        for element in subs[k]['sublayers']:
                            element['hidden'] = bool((element.get('_shapeTag',1) ^ mask) & mask)
                if mask is not None:
                    subs[k]['_shapeSourceFilter'] = key
            else:
                walk(c)
        if t.get('mask') is not None:
            walk(t['mask'])
    walk(glass)


def shadow_group(params, B):
    """Layers bit 13 (ForceDarkShadow; 0x240923afc tbnz w8,#13 -> 0x240923b30..0x240923c5c):
      color = Color.Resolved(.sRGB, 0, 0, 0, 1) (0x240923b5c); P'.shadow copied to x19+0x2d0 (0x240923b70..0x240923bb0),
      nil (sub_240917f64) -> zeros: radius = shadow+0x30 (shadowRadius), offset = (shadow+0x00, shadow+0x08) (doubles)
      shadow(inset: 0, color:, radius:, offset:, knockout: true, inverted: false) (0x240923c00)
      GroupLayer(_, blend: .mode(0) (0x240923c18 str wzr), opacity: nil ? 0 : shadow+0x80 (Float)) (0x240923c58)
    appended to the group list right after the backdrop group."""
    sh = params.get('shadow')
    if sh is None:
        r, off, op = 0.0, (0.0, 0.0), 0.0
    else:
        r, off, op = sh['shadowRadius'], sh['offset'], float(F(sh['opacity']))
    eff = {'class': 'CASDFShadowEffect', 'radius': r, 'offset': [off[0], off[1]], 'punchout': 1, 'invert': 0,
           'color': _cg(cgcolor((0.0, 0.0, 0.0, 1.0)))}
    return _sdf_layer(eff, B, opacity=op, blend=0)


def chiclet_fill_group(tail, B, has_tints=False, contour_gradient=2, clips=True):
    """Layers bit 10 (0x2409247d8 tbnz w28,#10 -> 0x240924b4c -> sub_24094fd18(colorScheme = ResolvedRecipe.colorScheme
    (x19+0x238, copied at 0x2409236e8), last Resolved.tints element, w3 = tints empty, w4)):
      dark (== ColorScheme.dark GOT 0x28f9fe3b0, 0x240950044): c2 = 0x3d78f8f9; light: c2 = tints empty ? 0x3dcccccd
      : 0x3d989899 (0x2409500e0..0x2409501e0); Color.Resolved(.sRGB, c2, c2, c2, 1) (0x2409501f8)
      sub_24096e854() (SolariumContourGradient byte, default 2): 2 -> color(c2, inset: 0) (0x24095064c) with
      GroupLayer(blend: .mode(2) (screen, 0x240950650), opacity 1) (0x240950690); 1 -> customFill path (not transcribed)
    The group goes to the pass-through group of 0x240924d8c."""
    if tail.get('colorScheme') == 1:
        u = 0x3d78f8f9
    else:
        u = 0x3d989899 if has_tints else 0x3dcccccd
    v = srgb_decode(_fbits(u))                                 # Color.Resolved.init(.sRGB): sRGB -> linear
    if contour_gradient == 1:
        # Resolved.GradientFill (0x240950838) creates CAGradientLayer, bridges
        # the two Color.Resolved.cgColors and installs these literal points.
        # Constants: 0x2409b6210..250; group construction 0x240950234..754.
        start_bits = 0x3df8f8f9 if tail.get('colorScheme') == 1 else 0x3e189899 if has_tints else 0x3e4ccccd
        first = srgb_decode(_fbits(start_bits))
        def gradient(start, end, colors, blend=0):
            node = _node('CAGradientLayer', None, B, allowsGroupOpacity=True,
                         props={'colors': [_cg(cgcolor(c)) for c in colors], 'locations': None,
                                'startPoint': list(start), 'endPoint': list(end), 'type': 'axial',
                                'colorMap':None,'colorSpace':None,'interpolations':None,'noiseScale':1,'premultiplied':0})
            if blend:
                node['compositingFilter'] = BLEND_FILTER[blend]
            return node
        items = [gradient((0.5,1.0),(0.5,0.0),[(first,first,first,1.0),(0.0,0.0,0.0,1.0)]),
                 _sdf_layer({'class':'CASDFShadowEffect','radius':3.0,'offset':[0.0,2.0],
                             'punchout':0,'invert':0,'color':_cg(cgcolor((0.0,0.0,0.0,1.0))),
                             '_effectOffset':3.0},B,blend=23),
                 gradient((0.5,0.3),(0.5,0.7),[(v,v,v,1.0),(v,v,v,1.0)],blend=21)]
        if clips:
            items.append(_sdf_layer({'class':'CASDFFillEffect','color':_cg(cgcolor((1.0,1.0,1.0,1.0)))},B,blend=22))
        group = _group_container(items,B,'compositing')
        group['compositingFilter'] = BLEND_FILTER[2]
        return group
    if contour_gradient != 2:
        raise ArithmeticError('Apple asserts at 0x2409507e4 if an absent contour recipe reaches its layer builder')
    eff = {'class': 'CASDFFillEffect', 'color': _cg(cgcolor((v, v, v, 1.0)))}
    return _sdf_layer(eff, B, opacity=1.0, blend=2)


def inner_glow_group(params, B):
    """Layers bit 14 (0x2409252d8 tbnz w25,#14 -> inline 0x240925364..0x2409255b4):
      innerGlow (P'+0x3c8: hdr Float, opacity Float, radius Double, nil tag +0x3d8; nil -> zeros, 0x2409253e4..0x240925408)
      color = ResolvedHDR(Color.Resolved(.sRGBLinear, hdr, hdr, hdr, 1), headroom hdr > 1 ? hdr : nil) (0x240925440..64)
      shadow_v2(inset: 0, color:, radius: innerGlow.radius, offset: (0, 0), knockout: true, inverted: true) (0x24092548c)
      GroupLayer(_, blend: .mode(27) (plusLighter, 0x240925490), opacity: innerGlow.opacity) (0x2409254dc)
      group(type: .compositing (GOT 0x28fa00560), layers: [that], filters: []) (0x2409254f8), GroupLayer(opacity 1)
      (0x240925554).  A headroom (hdr > 1) never occurs in the captures."""
    g = params.get('innerGlow')
    hdr, op, r = (0.0, 0.0, 0.0) if g is None else (g['hdr'], float(F(g['opacity'])), g['radius'])
    eff = {'class': 'CASDFShadowEffect', 'radius': r, 'offset': [0.0, 0.0], 'punchout': 1, 'invert': 1,
           'color': _cg(cgcolor((hdr, hdr, hdr, 1.0)))}
    return _group_container([_sdf_layer(eff, B, opacity=op, blend=27)], B, 'compositing')


def contrast_edge_group(params, B):
    """Layers bit 15 (0x2409252e8 tbnz w25,#15 -> 0x240925910 -> sub_2409268b0(hdr, opacity, width)):
      contrastEdge (P'+0x3b0: hdr Float, opacity Float, width Double, nil tag +0x3c0; nil -> zeros)
      colors = [Color.Resolved(.sRGBLinear, hdr, hdr, hdr, opacity) with alpha := 0 (0x240926a9c str wzr),
                Color.Resolved(.sRGBLinear, hdr, hdr, hdr, opacity) x 2] (0x240926a90 / 0x240926acc / 0x240926b04)
      distances = [0.25, 0.5 (constant pair 0x2409b31d0), width + 0.5 (0x240926b48)], interpolations [] (0x240926b64)
      GroupLayer(gradient, blend: .mode(26) (plusDarker, 0x240926b78), opacity 1) (0x240926bb4)."""
    c = params.get('contrastEdge')
    hdr, op, wd = (0.0, 0.0, 0.0) if c is None else (c['hdr'], c['opacity'], c['width'])
    col = _cg(cgcolor((hdr, hdr, hdr, op)))
    c0 = _cg(cgcolor((hdr, hdr, hdr, 0.0)))
    eff = {'class': 'CASDFGradientEffect', 'colors': [c0, col, _copy.deepcopy(col)],
           'distances': [0.25, 0.5, wd + 0.5], 'interpolations': [], 'premultiplied': 1}
    return _sdf_layer(eff, B, opacity=1.0, blend=26)


def highlight_v2(params, flags, design_idiom=0, focus_offset=(0.0, 0.0)):
    """sub_240920144 glassHighlight_v2 path (0x2409206f4 / 0x2409206fc: key.ycc != fill.ycc (sub_240943f00) or
    key.curvature != fill.curvature): two layers, key then fill.
      key : glassHighlight_v2(inset: highlights.inset, color: (1,1,1, key.opacity), height: key.height,
            angle: key.offset + d11, appliesDisplayAngle, curvature: key.curvature, spread: key.spread,
            amount: key.amount) (0x240920b90)
      fill: the same with fill values and angle fill.offset + (pi + d11) (0x240920c0c..0x240920c74)
      each GroupLayer(blend: .mode(0), opacity 1) (0x240920bd8 / 0x240920ca4), opacity := 0 when |opacity| < 0x39b504f3
      (0x240920ca8..0x240920cf8), gain = highlights.hdr, maxColorComponent = fmaxnm(hdr, 1) (0x240920f38..0x240920f4c),
      blend .colorMatrix(M) with M from the key ycc (sub_240995554 0x240920d68, fills, sub_240995c90) for the key
      layer and from the fill ycc (0x2409211e4..) for the fill layer.
    d11 as in highlight() (base angle unless appliesDisplayAngle)."""
    hl = params.get('highlights')
    if hl is None:
        return None
    ada = ((flags & 0x820) == 0x800)
    d11 = 0.0 if ada else highlight_base_angle(design_idiom, focus_offset)
    out = []
    for part, angle in (('key', hl['key']['offset'] + d11), ('fill', hl['fill']['offset'] + (PI + d11))):
        p = hl[part]
        y = p['ycc']
        M = ycc_matrix(IDENT, 1, y['black'], y['white'], y['saturation'])
        if y['normalFill'] is not None: M = fill_normal(M, y['normalFill'])
        if y['dodgeFill'] is not None: M = fill_dodge(M, y['dodgeFill'])
        if y['burnFill'] is not None: M = fill_burn(M, y['burnFill'])
        M = quantize_matrix(M)
        eff = {'class': 'CASDFGlassHighlightEffect', 'spread': float(p['spread']), 'amount': float(p['amount']),
               'curvature': float(p['curvature']), 'angle': angle, 'height': float(p['height']), 'global': int(ada),
               'color': _cg(cgcolor((1.0, 1.0, 1.0, p['opacity']))), '_effectOffset': float(hl['inset'])}
        filt = [{'type': 'vibrantColorMatrix', 'name': 'vibrantColorMatrix', 'enabled': True,
                 'inputs': {'inputBackdropAware': None, 'inputClampPreserveHue': None,
                            'inputColorMatrix': {'matrix': [float(v) for v in M]},
                            'inputClamp': float(F(fmaxnm(F(hl['hdr']), 1.0)))}}]
        op = 0.0 if abs(F(p['opacity'])) < F(0.00034526698) else 1.0
        out.append((eff, op, filt))
    return out


TEXT_TINT_NIL_SUBVARIANTS = (15, 16, 17, 18)                 # mask 0x78000 of 0x7800078000 (0x24092d85c)


def text_tint_colour(tail, tint_recipe):
    """sub_24092d69c(colorScheme, flags, &tintRecipe) -> ResolvedHDR? (the colour of a text glass's tint group):
    nil when tintRecipe byte 5 is 0x23..0x26 (default/chiclet/adaptiveColor/controlCenter) or a text subvariant 15..18
    ((1 << b5) & 0x7800078000, 0x24092d84c..0x24092d868), or when flags bit 2 (0x24092d89c); else
    Color.Resolved(.sRGB, v, v, v, 0.1 (0x3dcccccd)) with v = colorScheme == .dark ? 1 : 0 (0x24092d8c4..0x24092d8f4),
    headroom nil (0x7fc00000)."""
    if tint_recipe is None or tint_recipe.get('kind') != 'text' or not (tail['flags'] >> 10) & 1:
        return None                                            # only consulted with flags bit 10 (0x240928074)
    if tint_recipe.get('subvariant', 0) in TEXT_TINT_NIL_SUBVARIANTS or (tail['flags'] >> 2) & 1:
        return None
    v = 1.0 if tail.get('colorScheme') == 1 else 0.0
    lin = srgb_decode(F(v))
    return (lin, lin, lin, F(0.10000000149011612))


def text_tint_matrix(colour, tint_recipe, text_frost=None, *, color_scheme=0, flags=0):
    """Full text branch of sub_24092d91c, including chromatic foregrounds."""
    from .material_color import matrix
    return matrix(colour, color_scheme, flags, tint_recipe.get('subvariant', 0),
                  frost=tint_recipe.get('frost'), default_frost=text_frost)


def tint_group(params, tail, B, tint_recipe=None, tints=None, text_frost=None, tint_mask=False, highlight_white=None, tint_tags=None):
    """Layers bit 17 (0x2409247d4 tbnz w28,#17 -> 0x2409248b8 -> sub_240927c54(P', colorScheme, flags, w258)), for the
    single-colour path taken by text glass (flags bit 10 set by EnvironmentFlags for text, 0x240928074):
      colour = last Resolved.tints element, else sub_24092d69c (text_tint_colour); none -> no group (0x240928164)
      SDF = gradient(colors: [(1,1,1,1), (1,1,1,1), (1,1,1,0)] (.sRGB, 0x2409282e0..0x240928368),
                     distances: [Double(tinting.d0), Double(d1), Double(d2)] (P'+0x1f4 {opacity, d0, d1, d2}, nil tag
                     +0x204 -> 0, 0x240928374..0x2409283e4), interpolations: [global 0x298f0e650 (once 0x298f05910),
                     constant 0x2409b3410] (dumped as CAMediaTimingFunctionBuiltin, CAMediaTimingFunction)) (0x24092845c)
      M = sub_24092d91c(colorScheme, sub_2409737b4(flags), &tintRecipe, colour, tinting.opacity) (0x240928874)
      layer = GroupLayer(SDF, blend: .backdropAwareColorMatrix(M) (GOT 0x28fa00520), opacity 1) (0x240928920);
      maxColorComponent = fmaxnm(sub_24096eab0() (SolariumHighlightWhite, default 1.2), 1) only when tintRecipe byte 5
      is not 0x23..0x26 and flags bit 15 is clear (0x240928924..0x240928984)
      sub_24096eb4c() (SolariumTintMask) false and max(d0, d1, d2) > 0 (computed when w258, 0x2409284d0..0x2409284e8):
        + color(Color.Resolved(.sRGB, 1,1,1,1), inset 0) with blend .mode(22) (destinationIn) (0x240928c70..0x240928cd4)
        -> group(type: .compositing, ...) (0x240928d44); else group(type: .passThrough, [layer]) (0x240928e24..0x240928e78)
      wrapped in GroupLayer(opacity 1) (0x240928ecc).  Tints (tintColor) and SolariumTintMask are not transcribed."""
    text_path = bool(tail['flags'] & (1 << 10))
    colours = [tints[-1]] if tints and text_path else list(tints or [])
    if not colours:
        colour = text_tint_colour(tail, tint_recipe)
        if colour is not None:
            colours = [colour]
    if not colours:
        return None
    ti = params.get('tinting')
    d = (0.0, 0.0, 0.0) if ti is None else tuple(float(F(x)) for x in ti['distances'])
    white = _cg(cgcolor((1.0, 1.0, 1.0, 1.0)))
    eff = {'class': 'CASDFGradientEffect', 'colors': [white, _copy.deepcopy(white), _cg(cgcolor((1.0, 1.0, 1.0, 0.0)))],
           'distances': list(d), 'interpolations': [{'class': 'CAMediaTimingFunctionBuiltin'},
                                                    {'class': 'CAMediaTimingFunction'}], 'premultiplied': 1}
    from .material_color import matrix
    recipe = tint_recipe or {'tag': 0x23}
    tag = recipe.get('subvariant', 0) if recipe.get('kind') == 'text' else recipe.get('tag', 0x23)
    style_flags = ((tail['flags'] >> 1) & 3) | ((tail['flags'] >> 22) & 4)  # sub_2409737b4
    layers = []
    for color_index, colour in enumerate(colours):
        M = matrix(colour, tail['colorScheme'], style_flags, tag, frost=recipe.get('frost'),
                   opacity=0.0 if ti is None else ti['opacity'], default_frost=text_frost)
        clamp = None
        if text_path and tag not in (0x23, 0x24, 0x25, 0x26) and not (tail['flags'] >> 15) & 1:
            hw = 1.2000000476837158 if highlight_white is None else highlight_white
            clamp = float(F(fmaxnm(F(hw), 1.0)))
        filt = [{'type': 'vibrantColorMatrix', 'name': 'vibrantColorMatrix', 'enabled': True,
                 'inputs': {'inputBackdropAware': 1, 'inputClampPreserveHue': None, 'inputColorMatrix': {'matrix': M},
                            'inputClamp': clamp}}]
        layer = _sdf_layer(_copy.deepcopy(eff), B, opacity=1.0, blend=0, filters=filt)
        if tints and not text_path:
            # 0x240928750: Filter(mask: tint.tags, value: ~0).
            # SDFLayer.update hides a shape when (shape.tags ^ value) & mask != 0
            # (0x22e275a34..a4c), while retaining all shapes in the host.
            layer['sublayers'] = [{'class': OWN_ELEMENT_SLOT,
                                   'filterTags': None if tint_tags is None else tint_tags[color_index]}]
        layers.append(layer)
    if tint_mask:
        group = _group_container(layers, B, 'passThrough')
        if max(d) > 0.0:
            # 0x240928aa4..c0c chooses a pass-through group and attaches the
            # white shape as a real mask, rather than a destination-in sibling.
            # SwiftUI.makeSDFEffects 0x22e278e44..ea4 calls CALayer.setMask.
            group['mask'] = _sdf_layer({'class': 'CASDFFillEffect', 'color': _copy.deepcopy(white)}, B)
        return group
    if max(d) > 0.0:
        layers.append(_sdf_layer({'class': 'CASDFFillEffect', 'color': _copy.deepcopy(white)}, B, opacity=1.0, blend=22))
        return _group_container(layers, B, 'compositing')
    return _group_container(layers, B, 'passThrough')


def layer_tree(params, tail, cfg=None, env=None, geom=None):
    """ResolvedRecipe (params + tail) -> CALayer subtree rooted at the SwiftUI SDFLayer (jdump.h format).
    tail: {'layers': u64 @0x408, 'flags': u64 @0x410, 'colorScheme': byte @0x418 (0 light, 1 dark; selects the default
    face foreground input), 'optimizationLevel': byte @0x419 (0 disabled, 1 lossless, 2 lossy)}.
    geom: {'w','h','radius','scale'} plus optional 'foreground' (face input, default FOREGROUND_DEFAULT[colorScheme]
    with alpha = INTERACTION_ALPHA[geom.get('interaction', 0)]), 'designIdiom', 'focusOffset'."""
    geom = geom or {}
    w, h, rad = geom['w'], geom['h'], geom['radius']
    # Corner geometry of the three shape layers (face, clip, SDF element), SwiftUICore: NSGlassEffectView's shape path is
    # Path(roundedRect:cornerRadius:style:) (0x22e0b3150: cornerRadius == 0 -> Path.Storage .rect, else .roundedRect
    # (FixedRoundedRect, style continuous)); the layer radius is min(min(w, h) * 0.5, r) for a rounded rect and 0 for a
    # rect (ShapeType.init 0x22dc51b8c..0x22dc51ba4 / 0x22dc51c34 -> updateContent 0x22dc5474c (face);
    # updateClipShapes 0x22e0f6e68..0x22e0f6e7c (clip); SDFLayer.update 0x22e275838..0x22e27584c (element)), and the
    # curve is kCACornerCurveContinuous iff the style byte == 1 (0x22dc54760 / 0x22e0f6e98 / 0x22e275850; GOT
    # 0x28f9f8fd0 = kCACornerCurveContinuous, 0x28f9f8fc8 = kCACornerCurveCircular, runtime B_gotname).  geom['radius']
    # is taken as the layer radius as given; geom['cornerCurve'] (default 'continuous') selects the curve.
    curve = geom.get('cornerCurve', 'continuous')
    cc = 1 if curve == 'continuous' else 0                     # CALayer continuousCorners (KVC) mirrors the curve
    scale = geom.get('scale', 2)
    pixel_length = 1.0 / scale                                 # EnvironmentValues.pixelLength (stroke width, see highlight())
    flags = tail['flags']
    # layer builder: copy + optimisation of the recipe (0x240923630..0x2409236bc), then params P' @x19+0x6d8,
    # layers -> [x19+0x280], flags -> [x19+0x218]
    params, layers = optimize(params, tail['layers'], tail.get('optimizationLevel', 0))
    B = (0, 0, w, h)
    # ---- content: SwiftUI hosting of the glass contents (AdaptiveColorProvider fill + clipped portal of the content view)
    fg = geom.get('foreground')
    if fg is None and 'colorScheme' in tail:
        fg = dict(FOREGROUND_DEFAULT[tail['colorScheme']])
        c = fg['color']
        fg['color'] = (c[0], c[1], c[2], INTERACTION_ALPHA[geom.get('interaction', 0)])
        # tint recipe of the adaptive colour: .controlCenter (0x26) when Configuration.Base == controlCenter
        # (0xc000000000000038), else .adaptiveColor (0x25) (Resolved.resolveAdaptiveColor 0x24097cdb4..0x24097cdd8,
        # Resolved.resolvedStyleProvider 0x24097d2f8, GlassMaterialProvider.resolveAdaptiveColor 0x240978760)
        fg['tintKind'] = geom.get('faceTintKind', fg['tintKind'])
    face_inputs = {'inputBackdropAware': 1, 'inputClampPreserveHue': None, 'inputClamp': None}
    if fg is not None:
        m = face_vcm(fg)
        face_inputs['inputColorMatrix'] = None if m is None else {'matrix': list(m)}
    face = _node('CALayer', None, B, cornerRadius=rad, cornerCurve=curve, allowsGroupOpacity=True,
                 contentsScale=scale, backgroundColor=WHITE, **{'kvc.continuousCorners': cc})
    face['filters'] = [{'type': 'vibrantColorMatrix', 'name': 'vibrantColorMatrix', 'enabled': True, 'inputs': face_inputs}]
    clip = _node('CALayer', None, B, cornerRadius=rad, cornerCurve=curve, masksToBounds=True, contentsScale=scale,
                 **{'kvc.continuousCorners': cc})
    clip['sublayers'] = [_node('CAPortalLayer', None, B, allowsGroupOpacity=True, contentsScale=scale,
                               props=_portal(1, matches_pos=1, matches_tf=1))]
    content = _node('CALayer', None, (0, 0, 0, 0))
    content['sublayers'] = [face, clip]
    # ---- the material's SDF groups (SwiftUICore SDFLayer.makeSDFEffects names them '@' + index, 0x22e2793ac..0x22e2793e4)
    groups = []
    # shape elements (SwiftUICore SDFLayer.update, see model/geometry.py): hosted by the first SDF layer (_host_elements)
    el = _node('CASDFElementLayer', None, B, cornerRadius=rad, cornerCurve=curve, allowsGroupOpacity=True,
               props={'operation': 'union', 'gradientOvalization': ovalization(params, flags), 'hitTestsAsFill': 1,
                      'contentsZeroValueDistance': 0, 'mode': 'bounds', 'contentsOneValueDistance': 1},
               **{'kvc.continuousCorners': cc})
    el['_shapeTag'] = geom.get('elementTag',1)
    holder = _node('CALayer', None, (0, 0, 0, 0), allowsGroupOpacity=True)
    holder['sublayers'] = [el]
    element_portal = _node(PORTAL_CLASS, None, (0, 0, 0, 0), allowsGroupOpacity=True, props=_portal(0))
    if layers & 0x5f:                                          # backdrop: 0x2409237fc..0x240923818 -> sub_240918fa8
        bf = background_filter(params, flags)
        bd = {'captureOnly': 0, 'allowsSubstituteColor': 0, 'allowsFilteredLuma': 1, 'substituteColor': None,
              'backdropRect': [0, 0, 0, 0], 'disablesOccludedBackdropBlurs': 0, 'ignoresOffscreenGroups': 0,
              'groupNamespace': 'owningContext', 'tracksLumaWhileHidden': 0, 'bleedAmount': 0, 'lumaUpdateRate': 0.25,
              'lumaSubrect': [0, 0, 0, 0], 'enabled': 1, 'usesGlobalGroupNamespace': 0, 'reducesCaptureBitDepth': 0,
              'allowsInPlaceFiltering': 0, 'preallocatesScreenArea': 0, 'zoom': 0, 'groupName': None,
              'disableFilterCache': 0, 'ignoresScreenClip': 0}
        bd['scale'] = float(F(params['backdropScale']))       # BackdropLayer.scale.setter 0x240919468 (Float)
        bd['updateRate'] = float(params['updateRate'])        # BackdropLayer.updateRate.setter 0x24091948c
        bd['windowServerAware'] = (flags >> 19) & 1           # allowsWindowServerAware.setter 0x240919474
        bd['tracksLuma'] = (flags >> 12) & 1                  # tracksLuminance.setter 0x24091947c
        bd['inverseMeshed'] = (flags >> 20) & 1               # inverseMeshed.setter 0x240919484
        bd['marginWidth'] = sdf_backdrop_margin(bf)           # CAFilterProvider.sdfBackdropMargin -> setMarginWidth: 0x22e27ac84
        gbi = glass_background_inputs(bf)
        gbi['inputShadowOffset'] = list(gbi['inputShadowOffset'])
        for k in ('inputShadowColorMatrixFillColor', 'inputFaceColorMatrixFillColor', 'inputBleedColorMatrixFillColor'):
            gbi[k] = _cg(gbi[k])
        lo, hi = sdf_output_range(params)                     # sub_24093bb30 -> outputSDF(inset: 0, range:)
        sdf = _node('CASDFLayer', '@0', B, allowsGroupOpacity=True,
                    props=_sdf_props({'minimum': -10000, 'maximum': hi, 'class': 'CASDFOutputEffect'}))
        sdf['sublayers'] = [{'class': ELEMENT_SLOT}]
        bdl = _node('CABackdropLayer', None, B, props=bd)
        bdl['filters'] = [{'type': 'glassBackground', 'name': 'glassBackground', 'enabled': True, 'inputs': gbi}]
        bdl['sublayers'] = [sdf]
        groups.append(bdl)
    if (layers >> 13) & 1:                                     # 0x240923afc tbnz w8,#13 (after the backdrop)
        groups.append(shadow_group(params, B))
    # pass-through group (0x240924d8c..0x240924e6c): bit 17 (tint group sub_240927c54), bit 10 (chiclet fill
    # sub_24094fd18), bit 12 (colour group 0x240924cac) collected in order (0x2409247d4..0x2409247dc), wrapped in
    # group(type: .passThrough) when non-empty
    passthrough = []
    if (layers >> 17) & 1:                                     # sub_240927c54 (no colour -> no group)
        tg = tint_group(params, tail, B, geom.get('tintRecipe'), geom.get('tints'), geom.get('textFrost'),
                        geom.get('tintMask', False), geom.get('highlightWhite'), geom.get('tintTags'))
        if tg is not None:
            passthrough.append(tg)
    if (layers >> 10) & 1:
        passthrough.append(chiclet_fill_group(tail, B, bool(geom.get('tints')), geom.get('contourGradient', 2),
                                             bool(flags & 0x80)))
    if (layers >> 12) & 1:
        passthrough.append(_sdf_layer({'class': 'CASDFFillEffect',
                                      'color': _cg(cgcolor((1.0, 0.0, 0.0, F(0.2))))}, B))
    if passthrough:
        groups.append(_group_container(passthrough, B, 'passThrough'))
    has_content_group = bool((layers >> 8) & 1)               # 0x240925044 tbz w25,#8 -> content group
    content_effect = tail.get('contentEffect', 0)             # ResolvedRecipe.contentEffect byte @0x41a
    if has_content_group and (layers >> 5) & 1 and content_effect == 2 and geom.get('lensSubstrate', True):
        # 0x24092504c tbnz w25,#5 -> 0x240925084 contentEffect == 2 -> sub_2409221fc (substrate test, not traced:
        # geom['lensSubstrate'], True in all captures) -> sub_24091c630 simple path:
        #   inner = group(type: content, layers: [GroupLayer(outputSDF(inset 0, range: sub_24093c068), opacity 1)],
        #                 filters: [caFilter(ForegroundFilter)]) as GroupLayer(opacity: contentOpacity) (0x24091d1d0)
        #   outer = GroupLayer(group(..., layers: [inner]), opacity 1.0) (0x24091d5e4)
        L = decode_lensing(params)
        lo, hi = lens_sdf_range(L)
        lsdf = _node('CASDFLayer', '@0', B, allowsGroupOpacity=True,
                     props=_sdf_props({'minimum': -10000, 'maximum': hi, 'class': 'CASDFOutputEffect'}))
        lsdf['sublayers'] = [{'class': ELEMENT_SLOT}]
        inner = _node(PORTAL_CLASS, '@0', B, opacity=float(F(params['contentOpacity'])), props=_portal(1))
        inner['filters'] = [{'type': 'glassForeground', 'name': None, 'enabled': True,
                             'inputs': glass_foreground_inputs(L)}]
        if geom.get('useHDRGainMultiply'):
            inner['filters'].insert(0,edr_gain_filter())
        inner['sublayers'] = [lsdf]
        outer = _node('CALayer', None, B)
        outer['sublayers'] = [inner]
        groups.append(outer)
    elif has_content_group and not (layers >> 5) & 1 and (layers >> 20) & 1:
        groups.append(displacement_content_group(params, B, geom.get('useHDRGainMultiply',False)))
    elif has_content_group:
        # sub_24091d760: group(type: content, layers: [], filters: [] (edrGainMultiply only if sub_24096e604()))
        # wrapped in GroupLayer(opacity: P'.contentOpacity @+0x10) (0x24091dac8..0x24091db04)
        content_portal = _node(PORTAL_CLASS, None, B, opacity=float(F(params['contentOpacity'])),props=_portal(1))
        if geom.get('useHDRGainMultiply'):
            content_portal['filters'] = [edr_gain_filter()]
        groups.append(content_portal)
    if (layers >> 20) & 1:                                     # 0x2409252d4 tbnz w25,#20 -> sub_24091e7d0
        groups.append(foreground_backdrop_group(params, B))
    if (layers >> 14) & 1:                                     # 0x2409252d8 tbnz w25,#14 -> 0x240925364
        groups.append(inner_glow_group(params, B))
    if (layers >> 22) & 1:                                     # 0x2409252dc tbnz w25,#22 -> sub_240926268
        groups.append(radiosity_group(params,B,focus_offset=geom.get('focusOffset',(0.0,0.0)),
                                      use_edr=geom.get('useHDRGainMultiply',False),
                                      disable_focus=geom.get('disableFocusForegroundEffects',False)))
    if (layers >> 21) & 1:                                     # 0x2409252e0 tbnz w25,#21 -> sub_24095dcd8
        groups.append(gradient_group(B))
    hv = None
    if (layers >> 9) & 1 and params.get('highlights') is not None:   # 0x2409252e4 tbnz w25,#9; nil check 0x2409256ac
        hv = highlight(params, flags, geom.get('designIdiom', 0), geom.get('focusOffset', (0.0, 0.0)), pixel_length)
        if hv is None:                                         # glassHighlight_v2 path (0x2409206f4 / 0x2409206fc)
            for eff, op, filt in highlight_v2(params, flags, geom.get('designIdiom', 0),
                                              geom.get('focusOffset', (0.0, 0.0))):
                groups.append(_sdf_layer(eff, B, opacity=op, blend=0, filters=filt))
    if hv is not None:
        hv = dict(hv)
        eff = {'class': hv['effect.class']}
        for k, v in hv.items():
            if k.startswith('effect.') and k != 'effect.class':
                kk = k[len('effect.'):]
                if kk in ('keyColor', 'fillColor'):
                    v = _cg(v)
                elif kk == 'colors':
                    v = [_cg(c) for c in v]
                elif kk == 'distances':
                    v = list(v)
                eff[kk] = v
        eff['_effectOffset'] = hv['effectOffset']
        hl = _node('CASDFLayer', None, B, allowsGroupOpacity=True, opacity=hv['opacity'], props=_sdf_props(eff))
        hl['filters'] = [{'type': 'vibrantColorMatrix', 'name': 'vibrantColorMatrix', 'enabled': True,
                          'inputs': {'inputBackdropAware': None, 'inputClampPreserveHue': None,
                                     'inputColorMatrix': {'matrix': list(hv['filter.vibrantColorMatrix.inputColorMatrix'])},
                                     'inputClamp': hv['filter.vibrantColorMatrix.inputClamp']}}]
        hl['sublayers'] = [{'class': ELEMENT_SLOT}]
        groups.append(hl)
    if (layers >> 15) & 1:                                     # 0x2409252e8 tbnz w25,#15 -> sub_2409268b0
        groups.append(contrast_edge_group(params, B))
    for k, g in enumerate(groups):
        g['name'] = '@%d' % k
    glass = _node('CALayer', None, B)
    glass['sublayers'] = groups
    _host_elements(glass, holder, element_portal)
    root = _node('SwiftUI.SDFLayer', None, B, contentsScale=scale)
    root['sublayers'] = [content, glass]
    if not has_content_group:
        # no content group in the material: SwiftUICore portals the content view at the SDFLayer level
        # (makeSDFEffects 0x22e279428..0x22e279528: SDFPortalLayer init + setHidesSourceLayer: YES). Validated on the
        # scrim captures; the condition's ivar (@0x294b97b00) setter was not traced.
        root['sublayers'].append(_node(PORTAL_CLASS, None, B, allowsGroupOpacity=True, props=_portal(1)))
    return root


def layer_values(params, tail, cfg=None, env=None, geom=None):
    """ResolvedRecipe -> {tools/flatten.py key: value} for the layer tree produced by layer_tree()."""
    return _flatten(layer_tree(params, tail, cfg, env, geom))
