"""SpecV1 construction for the public NSGlassEffectView styles (DesignLibrary, macOS 26.6.1 25G76 arm64e),
transcribed from the machine code (fork B of the GlassMaterialProvider extraction).

Output format: the canonical SpecV1 dict of model/specdec.py (== tools/dlstructs.spec() with IndexOrMap decoded
semantically). Doubles are Python floats; Swift Float fields are float32 values (stored as Python floats).

Inputs
  cfg   : dict  {'kind': u64 @cfg+0, 'v40': 40-bit value (u32 @+8 | u8 @+0xc << 32), 'b0d': u8 @+0xd,
                 'b0e': u8 @+0xe, 'flags': u64 @+0x18, 'layers': u64 @+0x28}   (cfg_from_bytes() decodes a capture)
  env   : dict  tools/dlstructs.env() (colorScheme 0 light / 1 dark, ...)
  flags : recipe flags (x2 of the recipe / spec builder: 0x6 normal, 0xe small glass)
  tuning: Solarium LiveTuning values (sub_240970680, NSUserDefaults suite "com.apple.SwiftUI" created by
          sub_2409a24e4): {'highlightWhite': float|None, 'noBlurReducedFrost': bool}; None = defaults unset
Entry points
  regular_recipe(cfg, env, flags, tuning) -> ('spec', SpecV1, post_flags) | ('recipe', name)   sub_240965348
  spec_clear(cfg, env, flags, tuning) -> SpecV1 ; clear_post_flags(cfg, flags)                 sub_240951e38
  (spec_regular = sub_240963eb8, spec_ba0 = sub_240962ba0, spec_900 = sub_240963900, spec_358 = sub_240963358,
   highlights_spec = sub_2409490f0, mod_d720 = sub_24094d720, spec_dd80 = sub_24094dd80, spec_a54 = sub_240951a54)
The SpecV1 is what evalspec (sub_240946344, x20) receives; the cfg handed to evalspec/post is the input cfg.
Only env.colorScheme (Environment field 1, via the metadata field-offset vector [meta+0x14]) and env.pixelLength
(offset 0, clear variants 1/2) are read by these functions.
Addresses are unslid dyld-cache addresses of DesignLibrary.
"""
import math, struct
import numpy as np

F = np.float32
PI = 3.141592653589793                      # 0x400921fb54442d18


def f32(x):
    return float(F(x))


def fbits(u):
    return struct.unpack('<f', struct.pack('<I', u))[0]


def dbits(u):
    return struct.unpack('<d', struct.pack('<Q', u))[0]


# ---------------------------------------------------------------- inputs

def cfg_from_bytes(b):
    """Decode the 0x30-byte configuration value the recipe functions receive in x0."""
    u64 = lambda o: struct.unpack_from('<Q', b, o)[0]
    u32 = lambda o: struct.unpack_from('<I', b, o)[0]
    return {'kind': u64(0), 'v40': u32(8) | (b[0xc] << 32), 'b0d': b[0xd], 'b0e': b[0xe],
            'flags': u64(0x18), 'u20': u64(0x20), 'layers': u64(0x28)}


DEFAULT_TUNING = {
    # sub_240970680 (struct copied to the LiveTuning object at +0x20/+0x48 by sub_24096f738)
    'highlightWhite': None,      # float default SolariumHighlightWhite (string 0x2409bbc30); >0 overrides 1.2 (+0xc)
    'noBlurReducedFrost': False,  # bool default SolariumNoBlurReducedFrost (0x2409bbc70) (+0x18, read by sub_24096ec7c)
}


# Process-wide Solarium tuning used when a builder is called with tuning=None (material_model.predict_recipe sets it
# from its 'solarium' input: {'highlightWhite': float or None, 'noBlurReducedFrost': bool}).
TUNING = None
from contextlib import contextmanager
from contextvars import ContextVar

_tuning = ContextVar('liquidglass_material_tuning', default=None)


def current_tuning():
    scoped = _tuning.get()
    return TUNING if scoped is None else scoped


@contextmanager
def tuning_scope(values):
    token = _tuning.set(values)
    try:
        yield
    finally:
        _tuning.reset(token)


def tuning_highlight_white(tuning):
    """struct+0xc: 0x240970a10..0x240970a2c: v = floatForKey(SolariumHighlightWhite); v > 0 ? v : 1.2f
    (constant pair (1.1f, 1.2f) @0x2409b6960). Read by sub_24096eab0 (live copy +0x2c when SolariumLiveTuning, else +0x54)."""
    tuning = current_tuning() if tuning is None else tuning
    v = None if tuning is None else tuning.get('highlightWhite')
    if v is not None and F(v) > F(0.0):
        return f32(v)
    return f32(fbits(0x3f99999a))           # 1.2f


def tuning_no_blur_reduced_frost(tuning):
    tuning = current_tuning() if tuning is None else tuning
    return bool(tuning and tuning.get('noBlurReducedFrost'))


def is_dark(env):
    # env.colorScheme == ColorScheme.dark (GOT 0x28f9fe3b0 -> $s7SwiftUI11ColorSchemeO4darkyA2CmFWC, case index 1)
    return env['colorScheme'] == 1


# ---------------------------------------------------------------- colours

def _srgb_to_linear(c):
    """SwiftUICore Color.Resolved.init(colorSpace: .sRGB, ...) per component (0x22dbdbd70..0x22dbdbe14):
    a = |c|; a <= 0.04045f ? a*0.07739938f : (a == 1 ? 1 : powf(a*0.94786733f + 0.05213270f, 2.4f)); sign restored."""
    c = F(c)
    a = c if c > F(0) else -c
    if a <= F(fbits(0x3d25aee6)):
        lin = F(a * F(fbits(0x3d9e8391)))
    elif a == F(1.0):
        lin = F(1.0)
    else:
        x = F(F(a * F(fbits(0x3f72a76f))) + F(fbits(0x3d55891a)))
        from . import layers as _L
        lin = F(_L.libm_powf(x, F(fbits(0x4019999a))))                # Apple libm powf (lg_applepowf)
    return lin if c > F(0) else -lin


def srgb(r, g, b, a):
    """Color.Resolved(colorSpace: .sRGB (GOT 0x28fa00038), red:green:blue:opacity:) -> linear extended sRGB floats."""
    return (float(_srgb_to_linear(r)), float(_srgb_to_linear(g)), float(_srgb_to_linear(b)), f32(a))


# ---------------------------------------------------------------- struct helpers

def ycc(black, white, sat, normal=None, dodge=None, burn=None):
    return {'black': f32(black), 'white': f32(white), 'saturation': f32(sat),
            'normalFill': normal, 'dodgeFill': dodge, 'burnFill': burn}


def clm_df(lo, hi, olo, ohi, rev=0, umr=None, umt=None):
    return {'inputRange': (float(lo), float(hi)), 'outputRange': (f32(olo), f32(ohi)), 'reverseOutput': rev,
            'upperMaxInputResult': None if umr is None else f32(umr), 'upperMaxInputTransition': umt}


def clm_dd(lo, hi, olo, ohi, rev=0, umr=None, umt=None):
    return {'inputRange': (float(lo), float(hi)), 'outputRange': (float(olo), float(ohi)), 'reverseOutput': rev,
            'upperMaxInputResult': umr, 'upperMaxInputTransition': umt}


def dist(value, kind):
    return {'value': float(value), 'kind': kind}


# ---------------------------------------------------------------- sub_2409490f0: SpecV1.Highlights

def highlights_spec(env, tuning=None):
    """sub_2409490f0 (x0 = env, x8 = out, 408 bytes)."""
    dark = is_dark(env)
    if dark:
        # 0x2409492a4..0x240949318: dodge = sRGB(0.6, 0.6, 0.6, 1.0); black/white @0x2409b59c8; saturation 1.2f
        dodge = srgb(fbits(0x3f19999a), fbits(0x3f19999a), fbits(0x3f19999a), 1.0)
        bw = struct.unpack('<ff', struct.pack('<II', 0x3d75c28f, 0x3f19999a))        # (0.06, 0.6) @0x2409b59c8
        sat = fbits(0x3f99999a)
    else:
        # 0x24094931c..0x240949330: dodge nil; black/white @0x2409b59c0 = (0.9, 1.0); saturation 1.5
        dodge = None
        bw = (fbits(0x3f666666), 1.0)
        sat = 1.5
    y = ycc(bw[0], bw[1], sat, None, dodge, None)
    return {'white': tuning_highlight_white(tuning),                 # s8 = sub_24096eab0()
            'keyOpacity': 1.0, 'fillOpacity': 1.0,                  # 0x240949338 fmov.2s #1.0 -> +4/+8
            'keyHeight': {'tag': 0, 'const': 1.0},                  # +0x10 = 1.0, tag +0x51 = 0
            'fillHeight': {'tag': 0, 'const': 1.0},                 # +0x58 = 1.0, tag +0x99 = 0
            'keyYCC': dict(y), 'fillYCC': dict(y),
            'keyOffset': 0.0, 'fillOffset': 0.0,                    # +0x130/+0x138
            # +0x140: q @0x2409b59a0 (166, 201.3), q @0x2409b59b0 (pi/2, 160 deg); tag +0x181 = 1 (strh 0x101 @+0x180)
            'spread': {'tag': 1, 'clm': clm_dd(166.0, 201.3, 1.5707963267948966, 2.792526803190927)},
            'amount': 0.5, 'curvature': 0.7}                        # +0x188 0x3fe0.., +0x190 0x3fe6666666666666


# ---------------------------------------------------------------- sub_240962ba0: base (key) SpecV1

def spec_ba0(cfg, env, flags, tuning=None):
    """sub_240962ba0 (x0 = cfg, x1 = env, x2 = flags, x8 = out SpecV1)."""
    cf = cfg['flags']
    e = cfg['b0e']                                                   # ldrb w8,[x20,#0xe] @0x240962cd8
    dark = is_dark(env)                                              # 0x240962cec..0x240962d38
    if dark:                                                         # 0x240962d5c
        a = fbits(0x3f47ae14) if ((flags & 2) == 0 and (cf >> 3) & 1) else fbits(0x3ecccccd)   # 0.78 / 0.4
        face_fill = srgb(0.0, 0.0, 0.0, a)
        shadow_fill = None                                           # w24 = 1 -> nil
        eb_bw = (0.0, 0.5)                                           # d12 @0x2409b6190
        sh_ws = (0.5, 1.0)                                           # @0x2409b61d0 (white, saturation)
        eb_sat = 1.0                                                 # s13
        face_white = fbits(0x3f19999a)                               # 0.6
        face_black = fbits(0x3e4ccccd)                               # s15 = 0.2
    else:                                                            # 0x240962e14
        shadow_fill = srgb(0.0, 0.0, 0.0, fbits(0x3df5c28f))         # 0.12
        a = fbits(0x3f59999a) if ((flags & 2) == 0 and (cf >> 3) & 1) else fbits(0x3ecccccd)   # 0.85 / 0.4
        face_fill = srgb(1.0, 1.0, 1.0, a)
        eb_bw = (fbits(0x3f666666), 1.0)                             # d12 @0x2409b59c0 (0.9, 1.0)
        sh_ws = (1.0, fbits(0x3fe66666))                             # @0x2409b61c8 (1.0, 1.8)
        face_black = 0.5                                             # s15
        face_white = fbits(0x3f83d70a)                               # 1.03
        eb_sat = fbits(0x3f99999a)                                   # s13 = 1.2
    hl = highlights_spec(env, tuning)                                # bl sub_2409490f0 @0x240962f2c
    scale = 0.25                                                     # s14
    if e == 0:                                                       # 0x240962fd0
        face_alpha = face_fill[3]
        face_sat = 1.0
        blur_lo, blur_hi = dbits(0x3ff5555555555555), 4.0            # d13, d8
    elif e == 1:                                                     # 0x240962f64
        face_sat = fbits(0x3fa66666) if dark else fbits(0x3f8ccccd)  # 1.3 / 1.1
        blur_lo = 0.0 if tuning_no_blur_reduced_frost(tuning) else dbits(0x3fe5555555555555)   # sub_24096ec7c
        blur_hi = blur_lo
        face_alpha = 0.0
        scale = 0.5
    else:                                                            # 0x240962ff0
        face_sat = fbits(0x3fa66666) if dark else fbits(0x3f8ccccd)
        face_alpha = 0.0
        blur_lo = blur_hi = 0.0
    if (cf >> 24) & 1:                                               # 0x240963024
        face_sat = 2.0
        if dark:
            face_white, face_alpha, face_black = 0.75, fbits(0x3f19999a), fbits(0x3e4ccccd)
        else:
            face_black, face_alpha, face_white = 0.25, fbits(0x3f4ccccd), fbits(0x3f83d70a)
    # 0x24096306c ..
    shadow_radius = 24.0 if (cf & 0x400000) == 0 else 20.0
    sh_hi = fbits(0x3ecccccd) if dark else 0.5                       # s15
    eb_hi = fbits(0x3f4ccccd) if dark else 0.5                       # s10
    amt_blur = (0.625, 40.0) if (cf & 0x40) == 0 else (0.3125, 9.0)  # bsl q @0x2409b6680 / q @0x2409b6670
    return {
        'backdropScale': f32(scale),
        'shadow': {'normalizedHeight': dbits(0x3fd999999999999a), 'normalizedAmount': amt_blur[0],
                   'blurRadius': amt_blur[1], 'opacity': clm_df(48.0, 160.0, 0.25, sh_hi, rev=1),
                   'shadowRadius': shadow_radius, 'offset': (0.0, 8.0),
                   'ycc': ycc(0.0, sh_ws[0], sh_ws[1], shadow_fill), 'vibrancyContribution': clm_dd(64.0, 160.0, 0.0, 1.0)},
        'blur': {'opacity': 1.0, 'opacities': (1.0, 0.5, 0.5, 1.0, 1.0),
                 'distances': (dist(-0.5, 1), dist(-1.0, 0), dist(0.0, 0), dist(0.0, 0), dist(2.0, 2)),
                 'blurRadius': clm_dd(48.0, 160.0, blur_lo, blur_hi)},
        'refraction': {'normalizedInnerHeight': 0.25, 'innerHeightRange': (0.0, 20.0), 'normalizedInnerAmount': -0.8,
                       'innerAmountRange': (-60.0, math.inf), 'normalizedOuterHeight': 0.125,
                       'normalizedOuterAmount': 0.2, 'outerOpacity': f32(fbits(0x3e99999a))},
        'edgeBleed': {'opacity': clm_df(64.0, 160.0, 0.0, eb_hi), 'normalizedHeight': dbits(0x3fd6666666666666),
                      'normalizedAmount': dbits(0x3fd6666666666666), 'normalizedBlurRadius': 0.7, 'maxBlurRadius': 160.0,
                      'ycc': ycc(eb_bw[0], eb_bw[1], eb_sat), 'useDarkenBlending': 0 if dark else 1},
        'faceEffect': {'opacity': 1.0, 'ycc': ycc(face_black, face_white, face_sat,
                                                   (face_fill[0], face_fill[1], face_fill[2], f32(face_alpha)))},
        'highlights': hl,
    }


# ---------------------------------------------------------------- sub_240963900: inactive (nokey) SpecV1

def spec_900(cfg, env, flags, tuning=None):
    """sub_240963900 (x0 = cfg, x1 = env, x2 = flags, x8 = out): the sub_240962ba0 spec (same inputs,
    bl @0x240963af0) with the shadow/blur/refraction/bleed modulations removed and a dimmer face."""
    import copy
    s = copy.deepcopy(spec_ba0(cfg, env, flags, tuning))
    cf = cfg['flags']; e = cfg['b0e']
    dark = is_dark(env)                                              # w23 @0x240963aa4
    face = s['faceEffect']['ycc']
    black, white, sat, fill = face['black'], face['white'], face['saturation'], face['normalFill']
    if dark:
        if (cf >> 24) & 1:                                           # 0x240963c44
            black = f32(fbits(0x3ecccccd))                           # 0.4
        else:                                                        # 0x240963b14
            fill = srgb(0.0, 0.0, 0.0, fbits(0x3eb33333))            # 0.35
    else:
        white = 0.75                                                 # 0x240963b7c
        if not (cf >> 24) & 1:                                       # 0x240963b84
            fill = srgb(1.0, 1.0, 1.0, fbits(0x3eb33333))
            white = f32(fbits(0x3f733333))                           # 0.95
    if e == 0:                                                       # 0x240963c54
        blo, bhi = 2.0, 4.0
    elif e == 1:                                                     # 0x240963bfc: sub_24096ec7c
        blo = bhi = 0.0 if tuning_no_blur_reduced_frost(tuning) else 1.0
    else:                                                            # 0x240963c38
        blo = bhi = 1.0
    s['shadow']['opacity']['outputRange'] = (0.0, 0.0)               # str d2(=0),[x21,#0x30]
    s['blur']['opacities'] = (1.0, 1.0, 1.0, 1.0, 1.0)               # str q(1.0f x4),[out+0x104]; [x21+0x114] = 1.0f
    s['blur']['distances'] = tuple(dist(0.0, 0) for _ in range(5))   # 0x240963d18..0x240963d8c
    s['blur']['blurRadius']['outputRange'] = (blo, bhi)              # stp d1,d0,[x21,#0x178]
    s['refraction']['normalizedOuterHeight'] = 0.0                   # stp xzr,xzr,[x21,#0x1e0]
    s['refraction']['normalizedOuterAmount'] = 0.0
    s['refraction']['outerOpacity'] = 0.0                            # str wzr,[x21,#0x1f0]
    s['edgeBleed']['opacity']['outputRange'] = (0.0, 0.0)            # str d2,[x21,#0x208]
    s['faceEffect']['ycc'] = dict(face, black=black, white=white, saturation=sat, normalFill=fill)
    return s


# ---------------------------------------------------------------- sub_240963358: inactive variant for kind 0x13

def spec_358(cfg, env, flags, tuning=None):
    """sub_240963358 (called by sub_240963eb8 @0x240964650 when v40 == 0xc000000000 and kind == 0x13)."""
    import copy
    s = copy.deepcopy(spec_ba0(cfg, env, flags, tuning))            # bl @0x240963544
    cf = cfg['flags']; e = cfg['b0e']
    dark = is_dark(env)                                              # w24
    face = s['faceEffect']['ycc']
    sat = face['saturation']                                         # s9 = base+0x2a4
    if (cf >> 24) & 1:                                               # 0x2409635d0
        black, white, fill = face['black'], face['white'], face['normalFill']
    elif dark:                                                       # 0x24096357c
        fill = srgb(0.0, 0.0, 0.0, 0.0)
        black, white = fbits(0x3e19999a), fbits(0x3e99999a)          # 0.15, 0.3
    else:                                                            # 0x240963640
        white = fbits(0x3f75c28f)                                    # 0.96
        fill = srgb(white, white, white, fbits(0x3d23d70a))          # (0.96,0.96,0.96) opacity 0.04
        black = fbits(0x3f4ccccd)                                    # 0.8
    if e == 0:
        blo, bhi = 6.0, 12.0                                         # 0x240963698
    elif e == 1:
        blo = bhi = 0.0 if tuning_no_blur_reduced_frost(tuning) else 1.0
    else:
        blo = bhi = 1.0
    s['shadow']['opacity']['outputRange'] = (0.0, 0.0)
    s['blur']['opacities'] = (1.0, 1.0, 1.0, 1.0, 1.0)
    s['blur']['distances'] = tuple(dist(0.0, 0) for _ in range(5))
    s['blur']['blurRadius']['outputRange'] = (blo, bhi)
    s['blur']['blurRadius']['reverseOutput'] = 0                     # strb wzr,[x21,#0x188]
    s['refraction']['normalizedOuterHeight'] = 0.0
    s['refraction']['normalizedOuterAmount'] = 0.0
    s['refraction']['outerOpacity'] = 0.0
    s['edgeBleed']['opacity']['outputRange'] = (0.0, 0.0)
    s['faceEffect']['ycc'] = dict(face, black=f32(black), white=f32(white), saturation=sat, normalFill=fill)
    return s


# ---------------------------------------------------------------- sub_24094d720: "reduced" modulation (bit 4)

def mod_d720(s, env, a, b):
    """sub_24094d720 (x20 = SpecV1, x0 = env, w1 = a, w2 = b), in place."""
    s['edgeBleed']['opacity']['outputRange'] = (0.0, 0.0)            # str d0(0),[x19,#0x208]
    r = s['refraction']                                              # 0x1b0..0x1f4 = 0
    r['normalizedInnerHeight'] = 0.0; r['innerHeightRange'] = (0.0, 0.0); r['normalizedInnerAmount'] = 0.0
    r['innerAmountRange'] = (0.0, 0.0); r['normalizedOuterHeight'] = 0.0; r['normalizedOuterAmount'] = 0.0
    r['outerOpacity'] = 0.0
    s['blur']['opacities'] = (1.0, 1.0, 1.0, 1.0, 1.0)               # str q(1.0f),[spec+0x104]; [0x114] = 1.0f
    s['blur']['blurRadius']['outputRange'] = (35.0, 50.0)            # 0x4041800000000000, 0x4049000000000000
    y = s['faceEffect']['ycc']
    dark = is_dark(env)
    if dark:
        if a & 1:
            y['white'] = f32(F(y['white']) + F(fbits(0xbe99999a)))   # += -0.3f
        else:
            y['black'] = y['white'] = f32(fbits(0x3e4ccccd))          # (0.2, 0.2)
        y['saturation'] = f32(fbits(0x3f333333))                     # 0.7
    else:
        y['saturation'] = f32(fbits(0x3f666666))                     # 0.9
        if a & 1:
            # fadd.2s (black, white) += (-0.3f, -0.5f) @0x2409b60b8
            y['black'] = f32(F(y['black']) + F(fbits(0xbe99999a)))
            y['white'] = f32(F(y['white']) + F(-0.5))
        else:
            y['black'] = y['white'] = f32(fbits(0x3f666666))          # (0.9, 0.9)
    s8 = F(fbits(0x3ecccccd)) if a & 1 else F(fbits(0x3f0ccccd))     # 0.4 / 0.55
    fill = y['normalFill']
    if fill is None:
        if not (b & 1):
            return s
    else:
        al = F(fill[3])
        s8 = s8 if al <= s8 else al                                  # fcmp s0,s8; fcsel s8,s8,s0,ls
        if not (b & 1):
            y['normalFill'] = (fill[0], fill[1], fill[2], float(s8))
            return s
    y['normalFill'] = srgb(0.0, 0.0, 0.0, s8) if dark else srgb(1.0, 1.0, 1.0, s8)
    return s


# ---------------------------------------------------------------- sub_240963eb8: regular SpecV1 builder

def _sext38(v):
    v &= (1 << 38) - 1
    return v - (1 << 38) if v >> 37 else v


def hl_opacity_for_kind(cfg, dark):
    """0x240965054..0x24096533c (bit-23 highlight opacity): cfg[0..0xd] is a two-word enum payload
    (kind @+0, 40-bit value @+8 whose top two bits are the case tag)."""
    kind, v40, b0d = cfg['kind'], cfg['v40'], cfg['b0d']
    L274 = fbits(0x3ecccccd) if dark else fbits(0x3e4ccccd)          # 0.4 / 0.2
    if (v40 >> 38) < 3:
        return L274
    hi = _sext38(v40); low38 = v40 & ((1 << 38) - 1)
    val = (hi << 64) | (kind & (2 ** 64 - 1))                       # signed 128-bit (hi:kind)
    if val <= 8:                                                     # cmp 8,kind ; ngcs xzr,hi ; b.ge
        if kind == 3 and low38 == 0:                                 # 0x24096531c
            return 0.5 if ((b0d - 1) & 0xffffffff) < 2 else fbits(0x3f666666)
        if kind == 7 and low38 == 0:
            return 1.0                                               # 0x240965314
        return L274
    # kind-9 (borrow) / (low38 - 1 + C) as a 128-bit unsigned compare against 2
    c = 1 if (kind & (2 ** 64 - 1)) >= 9 else 0
    x8 = ((kind & (2 ** 64 - 1)) - 9) & (2 ** 64 - 1)
    x9 = (v40 + 0x3fffffffff + c) & 0x3fffffffff
    if ((x9 << 64) | x8) < 2:
        return fbits(0x3f666666)                                     # 0.9
    if kind == 14 and low38 == 0:
        return fbits(0x3f666666)
    return L274


def spec_regular(cfg, env, flags, tuning=None):
    """sub_240963eb8 (x0 = cfg, x1 = env, x2 = flags, x8 = out SpecV1)."""
    import copy
    cf = cfg['flags']; b0d = cfg['b0d']
    if not (flags & 2):                                              # tbnz w25,#1 @0x240964030 not taken: P0
        s = copy.deepcopy(spec_ba0(cfg, env, flags, tuning))         # bl @0x24096407c
    elif b0d == 0xc:                                                 # 0x2409641c8
        s = copy.deepcopy(spec_ba0(cfg, env, flags, tuning))         # bl @0x240964220, then constants
        s['backdropScale'] = 1.0
        s['blur']['opacity'] = 0.0
        s['blur']['opacities'] = (0.0, 0.0, 0.0, 0.0, 0.0)
        s['blur']['distances'] = tuple(dist(0.0, 0) for _ in range(5))
        s['blur']['blurRadius']['outputRange'] = (0.0, 0.0)
        y = s['faceEffect']['ycc']
        s['faceEffect']['ycc'] = dict(y, black=0.0, white=1.0, saturation=1.0,        # d12 @0x2409b6188 = (0, 1)
                                      normalFill=None, dodgeFill=None, burnFill=None)
    elif (cf & 2) and not (cf & 4):                                  # 0x2409643c0
        s = copy.deepcopy(spec_ba0(cfg, env, flags, tuning))         # bl @0x240964414
    elif cfg['v40'] == 0xc000000000 and cfg['kind'] == 0x13:         # 0x2409645e4
        s = spec_358(cfg, env, flags, tuning)                        # bl @0x240964650
    else:
        s = spec_900(cfg, env, flags, tuning)                        # bl @0x240964858
    # common tail (0x240964094.. for P0, 0x240964bdc.. otherwise)
    if (cf & 0x20) and not (flags & 0x200):
        s['refraction']['normalizedInnerHeight'] = 0.0               # str xzr,[x19,#0x690]
        lo0, hi0 = s['blur']['blurRadius']['outputRange']
        lo = lo0 * 4.0
        hi = hi0 + hi0
        hi = lo if hi <= lo else hi                                  # fcmp d1,d0 ; fcsel d1,d0,d1,ls
        if lo > hi:
            raise ArithmeticError('brk #1 @0x240965340/0x240965344')
        s['blur']['blurRadius']['outputRange'] = (lo, hi)
    if (cf & 0x10) and not (flags & 0x80):
        mod_d720(s, env, 0, 1)                                       # bl sub_24094d720 (w1 = 0, w2 = 1)
    w28 = ((flags >> 8) & 1) if (cf & 8) else 1                      # tst x9,#8 ; csinc
    dark = is_dark(env)
    y = s['faceEffect']['ycc']
    if w28 == 0:
        if dark:                                                     # 0x240964cc4 / 0x240964180
            y['white'] = f32(F(y['white']) + F(-0.5))
            y['saturation'] = f32(fbits(0x3f333333))                 # 0.7
        else:                                                        # 0x240964df8 / 0x240964ce4
            y['saturation'] = f32(fbits(0x3f4ccccd))                 # 0.8
            y['black'] = f32(F(y['black']) + F(0.5))
    if (cf & 0x800000) and not (flags & 0x1000):                     # 0x240964e18 / 0x240964d08
        h = s['highlights']
        h['spread'] = {'tag': 0, 'const': PI}                        # [x19+0x908] = pi, tag [x19+0x949] = 0
        if not dark:
            h['curvature'] = 0.2                                     # 0x3fc999999999999a
        if not (cf & 2):
            w23 = 1
        elif not (cf & 4):
            w23 = 0
        else:
            w23 = 1 if (flags & 0x40) == 0 else 0
        if w23:
            bw = (fbits(0x3f19999a), fbits(0x3f6e147b)) if dark else (fbits(0x3d4ccccd), fbits(0x3eb33333))
        else:
            bw = (fbits(0x3f666666), 1.0) if dark else (0.0, fbits(0x3d4ccccd))
        black = srgb(0.0, 0.0, 0.0, 1.0)
        for k in ('keyYCC', 'fillYCC'):
            h[k] = dict(h[k], black=f32(bw[0]), white=f32(bw[1]), dodgeFill=black)
        if w28 != 0:
            o = f32(hl_opacity_for_kind(cfg, dark))
            h['keyOpacity'] = o; h['fillOpacity'] = o
            h['white'] = 1.0
    return s


# ================================================================ clear style (sub_240951e38)

def spec_dd80(env, tuning=None):
    """sub_24094dd80 (x8 = out, x1 = env): the clear base SpecV1 (no cfg dependence)."""
    shadow_fill = srgb(0.0, 0.0, 0.0, fbits(0x3dcccccd))            # 0.1
    face_fill = srgb(1.0, 1.0, 1.0, fbits(0x3ecccccd))              # 0.4
    return {
        'backdropScale': 0.25,
        'shadow': {'normalizedHeight': 0.4, 'normalizedAmount': 0.625,          # q @0x2409b60c0
                   'blurRadius': 40.0, 'opacity': clm_df(48.0, 160.0, 0.25, 0.75),  # q @0x2409b60d0, d @0x2409b6180
                   'shadowRadius': 24.0, 'offset': (0.0, 8.0),                  # q @0x2409b60e0, 0x4020..
                   'ycc': ycc(0.0, 1.0, fbits(0x3f99999a), shadow_fill),        # d @0x2409b6188, 1.2f
                   'vibrancyContribution': clm_dd(64.0, 160.0, 0.0, 1.0)},
        'blur': {'opacity': 1.0, 'opacities': (1.0, 0.5, 0.5, 1.0, 1.0),        # q @0x2409b6100, fmov.2s 1.0
                 'distances': (dist(-0.5, 1), dist(-1.0, 0), dist(0.0, 0), dist(0.0, 0), dist(2.0, 2)),
                 'blurRadius': clm_dd(48.0, 120.0, 3.0, 8.0)},                  # q @0x2409b6110 (120, 3), 8.0
        'refraction': {'normalizedInnerHeight': 0.25, 'innerHeightRange': (0.0, 20.0), 'normalizedInnerAmount': -0.8,
                       'innerAmountRange': (-60.0, math.inf), 'normalizedOuterHeight': 0.125,
                       'normalizedOuterAmount': 0.2, 'outerOpacity': 1.0},     # 0x2409b6120..0x2409b6150, 1.0f
        'edgeBleed': {'opacity': clm_df(64.0, 160.0, 0.0, 0.5), 'normalizedHeight': dbits(0x3fd6666666666666),
                      'normalizedAmount': dbits(0x3fd6666666666666), 'normalizedBlurRadius': 0.35,
                      'maxBlurRadius': 120.0,                                  # q @0x2409b6160
                      'ycc': ycc(0.75, 1.0, fbits(0x3f99999a)), 'useDarkenBlending': 1},   # d @0x2409b6198; strh 0x101
        'faceEffect': {'opacity': 1.0, 'ycc': ycc(0.5, 1.0, 1.0, face_fill)},   # q @0x2409b6170
        'highlights': highlights_spec(env, tuning),                            # bl sub_2409490f0 @0x24094ded0
    }


def spec_a54(cfg, env, tuning=None):
    """sub_240951a54 (x8 = out, x0 = cfg, x1 = env): clear SpecV1 before the per-variant (cfg+0xd) edits."""
    import copy
    s = copy.deepcopy(spec_dd80(env, tuning))                        # bl @0x240951b48
    b0d = cfg['b0d']
    if b0d in (6, 3):                                                # 0x240951b9c
        ops = (1.0, 1.0, 1.0, 1.0, 1.0)                              # v17 = 1.0f x4, s8 = 1.0
        black, white = fbits(0x3e19999a), fbits(0x3f75c28f)          # 0.15, 0.96
    else:
        ops = s['blur']['opacities']
        black, white = fbits(0x3d99999a), fbits(0x3f933333)          # 0.075, 1.15
    s['backdropScale'] = 0.5
    s['shadow']['opacity']['outputRange'] = (0.0, 0.0)               # str d7(0),[x20,#0x30]
    s['shadow']['vibrancyContribution']['outputRange'] = (0.0, 0.0)  # stur q6(0),[x20,#0xc8]
    s['blur']['opacities'] = ops
    s['blur']['blurRadius']['outputRange'] = (1.0, 1.0)              # stp x15,x15 (1.0),[x20,#0x178]
    s['blur']['blurRadius']['reverseOutput'] = 0
    s['refraction']['normalizedInnerHeight'] = dbits(0x3fd70a3d70a3d70a)   # 0.36
    s['refraction']['normalizedInnerAmount'] = -1.0
    s['refraction']['outerOpacity'] = 0.0
    s['edgeBleed']['opacity']['outputRange'] = (0.0, 0.0)
    s['faceEffect']['ycc'] = ycc(black, white, fbits(0x3f87ae14),   # saturation 1.06
                                 srgb(1.0, 1.0, 1.0, 0.0), None, None)
    return s


def spec_clear(cfg, env, flags, tuning=None):
    """sub_240951e38 (clear recipe) up to the evalspec call @0x2409538c0 (x20 = the returned SpecV1)."""
    import copy
    s = copy.deepcopy(spec_a54(cfg, env, tuning))                    # bl @0x24095201c
    cf = cfg['flags']; b0d = cfg['b0d']
    dark = is_dark(env)                                              # w20 @0x240952524 (== .dark)
    light = env['colorScheme'] == 0                                  # == .light (GOT 0x28f9fe3c0)
    h = s['highlights']; f = s['faceEffect']['ycc']; b = s['blur']; r = s['refraction']; eb = s['edgeBleed']

    def zero_hl_fills(spread_const):
        # keyYCC/fillYCC normal/dodge/burn fills -> nil, spread -> constant (tag 0)
        for k in ('keyYCC', 'fillYCC'):
            h[k] = dict(h[k], normalFill=None, dodgeFill=None, burnFill=None)
        h['spread'] = {'tag': 0, 'const': spread_const}

    if b0d in (1, 2):                                                # 0x240952830
        c4 = bool(cf & 4)
        r['normalizedInnerHeight'] = dbits(0x3fbd70a3d70a3d71) if c4 else dbits(0x3fc70a3d70a3d70a)   # 0.115 / 0.18
        r['normalizedInnerAmount'] = dbits(0xbfd851eb851eb852) if c4 else -0.5                         # -0.38 / -0.5
        fac8 = F(fbits(0x3f333333)) if c4 else F(1.0)                # s8
        lo = env['pixelLength'] * 6.0                                # ldr d1,[env] ; fmul d10,d1,6.0 (NaN -> brk)
        if math.isnan(lo):
            raise ArithmeticError('brk #1 @0x24095398c')
        sat = 1.0 if light else fbits(0x3f87ae14)                    # 1.0 / 1.06
        white = fbits(0x3f8ccccd) if light else fbits(0x3f933333)    # 1.1 / 1.15
        black = fbits(0x3ef5c28f) if light else fbits(0x3d99999a)    # 0.48 / 0.075
        kop = F(h['keyOpacity'])
        h['keyOpacity'] = float(F(kop * F(fbits(0x3ecccccd)))) if c4 else float(kop)
        fac12 = F(fbits(0x3ecccccd)) if c4 else F(1.0)
        fill = None
        if b0d == 2 and (cf >> 24) & 1:                              # 0x240952a00
            if dark:                                                 # 0x240952a3c
                fill = srgb(0.0, 0.0, 0.0, fbits(0x3f19999a) if not c4 else fbits(0x3f266666))   # 0.6 / 0.65
                black, sat, white = fbits(0x3e4ccccd), 2.0, 0.75
            else:                                                    # 0x240952ec0
                fill = srgb(1.0, 1.0, 1.0, fbits(0x3f4ccccd) if not c4 else 0.75)                # 0.8 / 0.75
                white = fbits(0x3f83d70a) if not c4 else fbits(0x3f4ccccd)                         # 1.03 / 0.8
                sat, black = 2.0, 0.25
        # 0x240952f2c
        s['faceEffect']['ycc'] = ycc(black, white, sat, fill, None, None)
        s['faceEffect']['opacity'] = 1.0
        b['distances'] = (dist(-44.0, 0), dist(3.0, 0), dist(0.0, 0), dist(0.0, 0), dist(0.0, 0))
        r['outerOpacity'] = float(F(fac8 * F(r['outerOpacity'])))     # fmul s26,s8,s9
        h['fillOpacity'] = float(F(fac12 * F(h['fillOpacity'])))      # fmul s25,s12,s11
        if c4:
            eb['opacity']['outputRange'] = (0.0, 0.0)                # and.8b v20 with (cf&4)==0 mask
        bw = (fbits(0x3f0ccccd), 1.0)                                # d14 @0x2409b6340 (0.55, 1.0)
        h['keyYCC'] = dict(h['keyYCC'], black=f32(bw[0]), white=f32(bw[1]), saturation=f32(fbits(0x3f8ccccd)))
        h['fillYCC'] = dict(h['fillYCC'], black=f32(bw[0]), white=f32(bw[1]), saturation=f32(fbits(0x3f8ccccd)))
        zero_hl_fills(dbits(0x3ff38c35418a5bf6))                     # 70 deg
        b['opacity'] = 1.0; b['opacities'] = (1.0, 0.5, 0.5, 1.0, 1.0)   # q @0x2409b6100, d11 = 1.0f x2
        s['backdropScale'] = 0.25
        b['blurRadius']['outputRange'] = (lo, lo)
    elif b0d == 5:                                                   # 0x240952b78
        eb['ycc'] = ycc(0.0, 1.0, 1.0, None, None, None)             # d7 @0x2409b6188 ; s17 = 1.0 ; fills nil
        eb['useDarkenBlending'] = 0
        eb['normalizedHeight'], eb['normalizedAmount'] = 1.0, 2.0    # q6 @0x2409b6330
        eb['normalizedBlurRadius'], eb['maxBlurRadius'] = 1.0, 120.0 # q18 @0x2409b6320
        eb['opacity']['outputRange'] = (f32(fbits(0x3f19999a)), f32(fbits(0x3f19999a)))   # dup 0.6f
        r['normalizedOuterHeight'], r['normalizedOuterAmount'] = 1.0, 2.0
        r['outerOpacity'] = f32(fbits(0x3f19999a))
        b['blurRadius']['outputRange'] = (7.0, 7.0)
    elif b0d == 0xb:                                                 # 0x240952598: blur from the regular builder
        reg = spec_regular(cfg, env, flags, tuning)                  # bl sub_240963eb8 @0x2409525f0 (same cfg)
        s['blur'] = copy.deepcopy(reg['blur'])
    elif b0d == 0xc:                                                 # 0x240952aa4
        b['distances'] = tuple(dist(0.0, 0) for _ in range(5))
        b['opacity'] = 0.0; b['opacities'] = (0.0, 0.0, 0.0, 0.0, 0.0)
        b['blurRadius']['outputRange'] = (0.0, 0.0)
        s['faceEffect']['ycc'] = ycc(0.0, 1.0, 1.0, None, None, None)
        s['backdropScale'] = 1.0
    elif b0d == 0x14:                                                # 0x240952c14
        c4 = bool(cf & 4)
        b['distances'] = (dist(-44.0, 0), dist(3.0, 0), dist(0.0, 0), dist(0.0, 0), dist(0.0, 0))
        s['faceEffect']['opacity'] = 1.0
        s['faceEffect']['ycc'] = ycc(fbits(0x3ef5c28f) if light else fbits(0x3da3d70a),     # 0.48 / 0.08
                                     fbits(0x3f8ccccd), 1.0, None, None, None)             # white 1.1, sat 1.0
        r['normalizedInnerAmount'] = dbits(0xbfd851eb851eb852) if c4 else -0.5
        r['normalizedInnerHeight'] = dbits(0x3fbd70a3d70a3d71) if c4 else dbits(0x3fc70a3d70a3d70a)
        bw = (fbits(0x3f0ccccd), 1.0)
        h['keyYCC'] = dict(h['keyYCC'], black=f32(bw[0]), white=1.0, saturation=f32(fbits(0x3f8ccccd)))
        h['fillYCC'] = dict(h['fillYCC'], black=f32(bw[0]), white=1.0, saturation=f32(fbits(0x3f8ccccd)))
        zero_hl_fills(dbits(0x3ffa876cd8f2a161))                     # 95 deg
        b['opacity'] = 1.0; b['opacities'] = (1.0, 0.5, 0.5, 1.0, 1.0)
        b['blurRadius']['outputRange'] = (3.5, 3.5)
        s['backdropScale'] = 0.25
    elif b0d == 0x1a:                                                # 0x240952748
        eb['ycc'] = ycc(0.0, 1.0, 1.0, None, None, None)
        eb['useDarkenBlending'] = 0
        r['normalizedInnerAmount'] = dbits(0xbfd3333333333333) if dark else -1.0            # -0.3 / -1.0
        r['normalizedInnerHeight'] = dbits(0x3fc3333333333333) if dark else dbits(0x3fd70a3d70a3d70a)   # 0.15 / 0.36
        r['normalizedOuterHeight'] = dbits(0x3fc3333333333333)                              # 0.15
        r['normalizedOuterAmount'] = dbits(0x3feccccccccccccd)                              # 0.9
        r['outerOpacity'] = 1.0
        b['opacities'] = (0.0, 0.0, 1.0, 1.0, 1.0)                   # q @0x2409b3460 lanes 1..3, d11 = 1.0f x2
        eb['normalizedHeight'], eb['normalizedAmount'] = 0.5, 1.0    # q6 @0x2409b6210
        eb['normalizedBlurRadius'] = dbits(0x3fd6666666666666)       # 0.35 (lane 0), max from a54
        eb['opacity']['outputRange'] = (1.0, 1.0)
        b['blurRadius']['outputRange'] = (5.0, 5.0)
    # ---------------- common tail (0x240953480..)
    b = s['blur']; r = s['refraction']                               # (re-bind: the 0xb branch replaced s['blur'])
    if (cf & 0x20) and not (flags & 0x200):
        r['normalizedInnerHeight'] = 0.0                             # str xzr,[x19,#0x480]
        lo0, hi0 = b['blurRadius']['outputRange']
        lo = lo0 * 4.0; hi = hi0 + hi0
        hi = lo if hi <= lo else hi
        if lo > hi:
            raise ArithmeticError('brk #1 @0x240953988')
        b['blurRadius']['outputRange'] = (lo, hi)
    if (cf & 0x10) and not (flags & 0x80):
        mod_d720(s, env, 1, 1)                                       # bl @0x2409534d4 (w1 = 1, w2 = 1)
    w27 = ((flags >> 8) & 1) if (cf & 8) else 1
    f = s['faceEffect']['ycc']
    if w27 == 0:                                                     # 0x2409534ec
        f['white'] = f32(F(f['white']) + F(fbits(0xbeb33333)))       # -0.35
        f['saturation'] = f32(fbits(0x3f333333)) if dark else f32(fbits(0x3f4ccccd))    # 0.7 / 0.8
    if (cf & 0x800000) and not (flags & 0x1000):                     # 0x2409535bc
        h = s['highlights']
        h['spread'] = {'tag': 0, 'const': PI}
        if not dark:
            h['curvature'] = 0.2
        if not (cf & 2):
            w25 = 1
        elif not (cf & 4):
            w25 = 0
        else:
            w25 = 1 if (flags & 0x40) == 0 else 0
        bw = (fbits(0x3f19999a), fbits(0x3f6e147b)) if w25 else (fbits(0x3f666666), 1.0)   # (0.6, 0.93) / (0.9, 1.0)
        black = srgb(0.0, 0.0, 0.0, 1.0)
        for k in ('keyYCC', 'fillYCC'):
            h[k] = dict(h[k], black=f32(bw[0]), white=f32(bw[1]), dodgeFill=black)
        if w27 != 0:
            o = f32(hl_opacity_for_kind(cfg, dark))
            h['keyOpacity'] = o; h['fillOpacity'] = o
            h['white'] = 1.0
    return s


def clear_post_flags(cfg, flags):
    """Flags the clear recipe passes to post (sub_240915f18 @0x240953920): flags | (b0d == 0 ? 0x1780 : 0x1380)
    (0x2409538c4..0x240953910); the cfg passed to evalspec/post is the unmodified input cfg."""
    return flags | (0x1780 if cfg['b0d'] == 0 else 0x1380)


# ================================================================ regular recipe (sub_240965348) spec selection

def spec_regular_alt(cfg, env, flags, tuning=None):
    """sub_240965348 @0x24096598c..0x240965e20: sub_240962ba0(cfg, env, flags & ~2) with its own edits."""
    import copy
    s = copy.deepcopy(spec_ba0(cfg, env, flags & ~2, tuning))       # bl @0x2409659f0 (x2 = flags & ~2)
    cf = cfg['flags']
    s['shadow']['vibrancyContribution']['outputRange'] = (1.0, 1.0)  # fmov.2d v0,#1.0 ; stur q0,[x23,#0xc8]
    b = s['blur']
    if (cf & 0x20) and not (flags & 0x200):                          # 0x240965a9c
        s['refraction']['normalizedInnerHeight'] = 0.0               # str xzr,[x19,#0x240]
        lo0, hi0 = b['blurRadius']['outputRange']
        lo = lo0 * 4.0; hi = hi0 + hi0
        hi = lo if hi <= lo else hi
        if lo > hi:
            raise ArithmeticError('brk #1 @0x240965ee8')
        b['blurRadius']['outputRange'] = (lo, hi)
    if (cf & 0x10) and not (flags & 0x80):                           # 0x240965ad0
        mod_d720(s, env, 0, 1)
    w8 = ((flags >> 8) & 1) if (cf & 8) else 1                       # 0x240965af4
    dark = is_dark(env)
    y = s['faceEffect']['ycc']
    if w8 == 0:
        if dark:                                                     # 0x240965b7c
            y['white'] = f32(F(y['white']) + F(-0.5)); y['saturation'] = f32(fbits(0x3f333333))
        else:                                                        # 0x240965b9c
            y['saturation'] = f32(fbits(0x3f4ccccd)); y['black'] = f32(F(y['black']) + F(0.5))
    if (cf & 0x800000) and not (flags & 0x1000):                     # 0x240965bc0
        h = s['highlights']
        h['spread'] = {'tag': 0, 'const': PI}
        if not dark:
            h['curvature'] = 0.2
        if not (cf & 2):                                             # 0x240965ca8: s12,s13,s15,s14
            d_bw, l_bw = (fbits(0x3f19999a), fbits(0x3f6e147b)), (fbits(0x3d4ccccd), fbits(0x3eb33333))
        else:                                                        # 0x240965cdc
            d_bw, l_bw = (fbits(0x3f666666), 1.0), (0.0, fbits(0x3d4ccccd))
        bw = d_bw if dark else l_bw
        black = srgb(0.0, 0.0, 0.0, 1.0)
        for k in ('keyYCC', 'fillYCC'):
            h[k] = dict(h[k], black=f32(bw[0]), white=f32(bw[1]), dodgeFill=black)
        if w8 != 0:                                                  # 0x240965df0
            o = f32(fbits(0x3ecccccd) if dark else fbits(0x3e4ccccd))
            h['keyOpacity'] = o; h['fillOpacity'] = o
            h['white'] = 1.0
    return s


def regular_recipe(cfg, env, flags, tuning=None):
    """Spec selection of the regular recipe sub_240965348 (x0 = cfg, x1 = env, x2 = flags).
    Returns ('spec', SpecV1, post_flags) for the spec handed to evalspec, or ('recipe', name) when the recipe
    delegates to another recipe function."""
    kind, v40, b0d = cfg['kind'], cfg['v40'], cfg['b0d']
    if (flags & 2) and b0d == 4:                                     # 0x2409654d4
        return ('recipe', 'sub_24094e140')
    special = False
    if ((v40 >> 38) & 3) >= 3:                                       # 0x24096553c..0x240965560
        k = kind & (2 ** 64 - 1)
        c = 1 if k >= 3 else 0
        x8 = (k - 3) & (2 ** 64 - 1)
        x9 = (v40 + 0x3fffffffff + c) & 0x3fffffffff
        special = ((x9 << 64) | x8) >= 0x13
    if special:                                                      # 0x240965914
        low38 = v40 & 0x3fffffffff
        if kind == 0 and low38 == 0:
            special = False
        elif kind == 1 and low38 == 0:
            if b0d == 0x13:
                return ('recipe', 'sub_24095bbd4')                   # 0x240965980
            special = False
    if special:
        return ('spec', spec_regular_alt(cfg, env, flags, tuning), flags | 0x1380)   # eval @0x240965e8c, post @0x240965edc
    return ('spec', spec_regular(cfg, env, flags, tuning), flags | 0x13e0)            # eval @0x2409655f0, post @0x240965640
