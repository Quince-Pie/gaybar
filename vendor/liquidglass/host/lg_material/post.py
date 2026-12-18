"""Post-processing of evaluated Parameters: DesignLibrary sub_240915f18 and callees (arm64e, unslid addresses).

post(P, cfg, env, flags)                       sub_240915f18
  small/adaptive path                          sub_240962974 + sub_24096df60   (model/small.py)
  post_a  = sub_240916088(cfg, env, flags)     window-state / hdr handling
  post_b  = sub_24092ebb4(layers, flags)       Layers option-set filter + canonicalisation sub_24092fb0c

cfg is a dict (see model/cfg.py: kind, u40, variant_byte (+0xd), flags (+0x18), layers (+0x28)).
"""
import copy
from .pstruct import (F, get, zero_shadow, zero_blur, zero_refraction, zero_edgebleed, zero_highlights, zero_face,
                     set_shadow, set_blur, set_edgebleed, set_highlights, refraction_outer_zero_check)
from .evalspec import clm_d, dims_D

INACTIVE_BLUR_MAP = {'inputRange': (48.0, 120.0), 'reverseOutput': 0, 'upperMaxInputResult': None,
                     'upperMaxInputTransition': None}          # consts 0x2409b2fe0 (in) / 0x2409b2fd0 (out)


def hdr_headroom(P):
    """sub_240917ca4 (post_a, cfg.flags bit 15): highlights.hdr = 1.0 (non-nil; nil -> zero highlights with hdr 1);
    sdrAdjustment.headroomTransitionPoint = 9999 (0x461c3c00), other SDR fields kept (0 if SDR was nil), non-nil."""
    h = get(P, 'highlights', zero_highlights)
    h['hdr'] = 1.0
    P['highlights'] = h                                   # sub_240917ff4: wrapped non-nil
    s = P['sdrAdjustment']
    if s is None:
        s = {'headroomTransitionPoint': 0.0, 'shadowOpacityShift': 0.0, 'faceDimming': {'whitePointShift': 0.0,
                                                                                      'distances': (0.0, 0.0)}}
    else:
        s = copy.deepcopy(s)
    s['headroomTransitionPoint'] = 9999.0
    P['sdrAdjustment'] = s


def sdr_neutral(P):
    """Pattern at 0x240916150 / 0x24092f13c / recipe tail: SDR = {headroom (0 if nil), shiftOpacity 0,
    faceDimming {whitePointShift 1.0, distances (0,0)}}, non-nil."""
    s = P['sdrAdjustment']
    head = 0.0 if s is None else s['headroomTransitionPoint']
    P['sdrAdjustment'] = {'headroomTransitionPoint': head, 'shadowOpacityShift': 0.0,
                          'faceDimming': {'whitePointShift': 1.0, 'distances': (0.0, 0.0)}}


def refraction_inner_off(P):
    """0x240916244..0x2409162e0 / post_b bit 3: inner := 0, nil when the rest is zero (outer height/amount,
    outerDistances, outerOpacity)."""
    r = get(P, 'refraction', zero_refraction)
    r['innerHeight'] = 0.0; r['innerAmount'] = 0.0
    if (r['outerHeight'] == 0 and r['outerAmount'] == 0 and r['outerDistances'][0] == 0 and r['outerDistances'][1] == 0
            and r['outerOpacity'] == 0):
        P['refraction'] = None
    else:
        P['refraction'] = r


def refraction_outer_off(P):
    """0x2409165c4..0x240916634 / post_b bit 4: outerHeight/outerAmount := 0, nil when inner, outerDistances and
    outerOpacity are zero."""
    r = get(P, 'refraction', zero_refraction)
    r['outerHeight'] = 0.0; r['outerAmount'] = 0.0
    P['refraction'] = None if refraction_outer_zero_check(r) else r


def lensing_clear(P):
    """sub_24093ba6c pattern (0x240916724 / post_b 0x24092f1b8): lensing fields +4 and +0x10 (float32) := 0; nil when
    the result is zero (lensing setter sub_24093ba6c: all words zero and aberration Angle == 0)."""
    if P['lensing'] is None:
        return
    import struct
    b = bytearray(bytes.fromhex(P['lensing']['raw']))
    b[4:8] = b'\0' * 4; b[0x10:0x14] = b'\0' * 4
    q = struct.unpack('<6Q', bytes(b))
    zero = q[0] == 0 and q[1] == 0 and q[2] == 0 and struct.unpack('<d', bytes(b[0x18:0x20]))[0] == 0 and q[4] == 0 and q[5] == 0
    P['lensing'] = None if zero else {'raw': bytes(b).hex()}


def inactive(P, cfg, env):
    """sub_240916330 (post_a when the window is not key-like: (cfg.flags & 2)==0 and (flags & 0x20)==0)."""
    c = cfg['flags']
    s = get(P, 'shadow', zero_shadow); s['opacity'] = 0.0; set_shadow(P, s)          # 0x2409165a8 str wzr,[x19,#0x3b0]
    refraction_outer_off(P)                                                            # 0x2409165c4..
    e = get(P, 'edgeBleed', zero_edgebleed); e['amount'] = 0.0; e['height'] = 0.0; set_edgebleed(P, e)  # 0x2409166c8
    lensing_clear(P)                                                                   # 0x240916724
    if not (c & 0x800000):                                                             # 0x2409167b4 tbnz w24,#23
        h = get(P, 'highlights', zero_highlights)
        h['key']['opacity'] = 0.0; h['fill']['opacity'] = 0.0                          # str wzr [x19,#0x1a8]/[#0x220]
        set_highlights(P, h)
    m = dict(INACTIVE_BLUR_MAP)                                                        # 0x2409169e0..0x240916a2c
    m['outputRange'] = (5.0, 10.0) if not (c & 0x10) else (200.0, 200.0)
    r = clm_d(m, dims_D(env))                                                          # sub_24093fdf4
    set_blur(P, {'radius': r + r, 'distances': (0.0,) * 5, 'opacities': (1.0,) * 5, 'opacity': 1.0})  # 0x240916a90..
    dark = env['colorScheme'] == 1                                                     # == ColorScheme (0x240916b08)
    if not (c & 0x10):                                                                 # 0x240916b28 tbnz w24,#4
        a = F(0.05) if dark else F(0.1)                                                # s3
        black = F(0.05) if dark else F(0.2)                                            # s8
        white = F(0.8) if dark else F(0.95)                                            # s9
        P['faceEffects'] = {'opacity': 1.0, 'ycc': {'black': black, 'white': white, 'saturation': 1.0,
                                                    'normalFill': (1.0, 1.0, 1.0, a), 'dodgeFill': None, 'burnFill': None}}
        return
    f = get(P, 'faceEffects', zero_face)                                               # 0x240916c08..
    if dark:
        f['ycc']['black'] = F(f['ycc']['black'] + F(-0.05))                            # 0x240916cc4 fadd s5,s3,s5
    else:
        f['ycc']['white'] = F(f['ycc']['white'] + F(-0.05))                            # 0x240916d94
    y = f['ycc']
    if (f['opacity'] == 0 and y['black'] == 0 and y['white'] == 0 and y['saturation'] == 0 and y['normalFill'] is None
            and y['dodgeFill'] is None and y['burnFill'] is None):
        P['faceEffects'] = None
    else:
        P['faceEffects'] = f


def reduce_motion(P):
    """sub_240917bac (post_a, cfg.flags bit 5 = reduce motion, unless flags bit 9): lensing +4/+0x10 := 0 (lensing
    setter sub_24093ba6c); refraction inner and outer height/amount := 0, nil when outerDistances and outerOpacity are 0."""
    lensing_clear(P)
    r = P['refraction']
    dist = (0.0, 0.0) if r is None else r['outerDistances']
    op = 0.0 if r is None else r['outerOpacity']
    nil = dist[0] == 0 and dist[1] == 0 and op == 0                                    # 0x240917c54..0x240917c74
    P['refraction'] = None if nil else {'innerHeight': 0.0, 'innerAmount': 0.0, 'outerHeight': 0.0, 'outerAmount': 0.0,
                                        'outerDistances': dist, 'outerOpacity': op}


def subdue(P, dark, shadow_flag, highlight_flag):
    """sub_240916e60(x1 = &env.colorScheme, x2 = shadow_flag, x3 = highlight_flag; self = P), in place."""
    r = P['refraction']                                                                # 0x240916f18..0x240916fc4
    if r is None:
        r = zero_refraction()
    else:
        r = copy.deepcopy(r); r['outerOpacity'] = F(r['outerOpacity'] * F(0.7))       # fmul s1,s1,0x3f333333
    zero = (r['outerHeight'] == 0 and r['outerAmount'] == 0 and r['innerHeight'] == 0 and r['innerAmount'] == 0
            and r['outerDistances'][0] == 0 and r['outerDistances'][1] == 0 and r['outerOpacity'] == 0)
    P['refraction'] = None if zero else r
    e = P['edgeBleed']                                                                 # 0x240916fc8..0x2409170d4
    if e is None:
        e = zero_edgebleed()
    else:
        e = copy.deepcopy(e); e['opacity'] = F(e['opacity'] * F(0.5))
    set_edgebleed(P, e)
    b = get(P, 'blur', zero_blur)                                                      # 0x2409170d8..0x24091713c
    b['radius'] = b['radius'] + b['radius'] if P['blur'] is not None else 0.0
    set_blur(P, b)
    if highlight_flag & 1:                                                             # 0x240917140
        h = P['highlights']
        if h is None:
            h = zero_highlights()
        else:
            h = copy.deepcopy(h); h['key']['opacity'] = F(h['key']['opacity'] * F(0.4))   # 0x2409172b4
        set_highlights(P, h)
        h = P['highlights']
        if h is None:
            h = zero_highlights()
        else:
            h = copy.deepcopy(h); h['fill']['opacity'] = F(h['fill']['opacity'] * F(0.4))  # 0x240917504
        set_highlights(P, h)
    if shadow_flag & 1:                                                                # 0x240917600
        s = P['shadow']
        if s is None:
            s = zero_shadow()
        else:
            s = copy.deepcopy(s); s['shadowRadius'] = s['shadowRadius'] * 0.6         # 0x240917710 (0x3fe3333333333333)
        set_shadow(P, s)
        s = P['shadow']
        if s is None:
            s = zero_shadow()
        else:
            s = copy.deepcopy(s); s['opacity'] = F(s['opacity'] * F(0.6))             # 0x24091787c (0x3f19999a)
        set_shadow(P, s)
    f = P['faceEffects']                                                               # 0x2409178f8..
    if f is None:
        f = zero_face()
        if dark: f['ycc']['black'] = F(-0.05)
        else: f['ycc']['white'] = F(-0.07)
    else:
        f = copy.deepcopy(f)
        if dark: f['ycc']['black'] = F(f['ycc']['black'] + F(-0.05))                   # 0x240917a18
        else: f['ycc']['white'] = F(f['ycc']['white'] + F(-0.07))                      # 0x240917adc (0xbd8f5c29)
    y = f['ycc']
    if (f['opacity'] == 0 and y['black'] == 0 and y['white'] == 0 and y['saturation'] == 0 and y['normalFill'] is None
            and y['dodgeFill'] is None and y['burnFill'] is None):
        P['faceEffects'] = None
    else:
        P['faceEffects'] = f


def post_a(P, cfg, env, flags):
    """sub_240916088."""
    P = copy.deepcopy(P)
    if not (flags & 2):                                                                # 0x2409160e4
        return P
    c = cfg['flags']
    if not (c & 4):
        w27 = 1
        call = not ((c & 2) or (flags & 0x20))
    elif flags & 0x400:
        w27 = 1
        call = not (flags & 0x20)
    else:
        w27 = 0
        call = not ((c & 2) or (flags & 0x20))
    if call:                                                                           # 0x240916110
        inactive(P, cfg, env)
        sdr_neutral(P)                                                                 # 0x240916150..0x240916178
    top = (cfg['u40'] >> 38) & 3
    if top == 3 and (cfg['u40'] & 0xffffffffff) == 0xc000000000 and cfg['kind'] == 1 and cfg['vbyte'] == 7:
        P['tinting'] = {'opacity': 1.0, 'distances': (-1.0, 0.0, 0.0)}                  # 0x2409161a0 (const 0x2409b2fc0)
    t = ((flags >> 6) & 1) | w27
    if not t and ((cfg['vbyte'] - 1) & 0xff) >= 3:                                     # 0x2409161b8..
        x8 = (cfg['u40'] >> 38) & 3
        if x8 == 1:
            w24, w23 = 0, 1
        elif x8 == 3 and cfg['kind'] == 2 and (cfg['u40'] & 0xffffffffff) == 0xc000000000:
            w23, w24 = (0 if (c & 0x800000) else 1), 1
        else:
            w23, w24 = 1, 1
        subdue(P, env['colorScheme'] == 1, w24, w23)                                   # sub_240916e60 @0x240916240
    if not (flags & 0x80) and (c & 0x10):                                              # 0x240916244
        refraction_inner_off(P)
    if not (flags & 0x200) and (c & 0x20):                                             # 0x2409162e4
        reduce_motion(P)                                                               # sub_240917bac
    if c & 0x8000:                                                                     # 0x2409162f4
        hdr_headroom(P)
    return P


# ---------------- post_b: Layers filter ----------------

def _face_off(P):
    """post_b bit 2 (0x24092efa4): faceEffects = {opacity 0, ycc {black 0, white 1, saturation 1, fills nil}}."""
    P['faceEffects'] = {'opacity': 0.0, 'ycc': {'black': 0.0, 'white': 1.0, 'saturation': 1.0, 'normalFill': None,
                                                'dodgeFill': None, 'burnFill': None}}


def _small_opt_off(P, name, a, b, zero_fields):
    pass


def post_b(P, layers, flags):
    """sub_24092ebb4(x0 = cfg.layers, x1 = flags, self = P)."""
    P = copy.deepcopy(P)
    if not (flags & 4):                                                                # 0x24092ebec
        return P
    L = layers
    if not (L & 0x2001):                                                               # 0x24092ec20: shadow layer off
        s = get(P, 'shadow', zero_shadow); s['opacity'] = 0.0; set_shadow(P, s)
    if not (L & (1 << 1)):                                                             # 0x24092eeb0: blur radius off
        b = get(P, 'blur', zero_blur); b['radius'] = 0.0
        P['blur'] = None if (all(x == 0 for x in b['distances']) and all(x == 0 for x in b['opacities'])
                             and b['opacity'] == 0) else b
    if not (L & (1 << 2)):                                                             # 0x24092efa4
        _face_off(P)
    if not (L & (1 << 3)):                                                             # 0x24092f010
        refraction_inner_off(P)
    if not (L & (1 << 4)):                                                             # 0x24092f094
        refraction_outer_off(P)
    if L & (1 << 5):                                                                   # 0x24092f11c -> 0x24092f2c0
        P['controlContentLensing'] = None
    elif not (L & (1 << 20)):                                                          # 0x24092f120 -> 0x24092f1b8
        lensing_clear(P)
        P['controlContentLensing'] = None                                              # falls into 0x24092f2c0
    # bit 5 clear and bit 20 set: 0x24092f124 continues at the bit-6 test (controlContentLensing kept)
    if not (L & (1 << 6)):                                                             # 0x24092f2d8: edge bleed off
        e = get(P, 'edgeBleed', zero_edgebleed); e['amount'] = 0.0; e['height'] = 0.0
        set_edgebleed(P, e)
        s = get(P, 'shadow', zero_shadow); s['vibrancyContribution'] = 0.0; set_shadow(P, s)   # 0x24092f5f8
    if not (L & (1 << 9)):                                                             # 0x24092f684: highlights off
        h = get(P, 'highlights', zero_highlights)
        h['key']['opacity'] = 0.0; h['fill']['opacity'] = 0.0
        set_highlights(P, h)
    if not (L & (1 << 14)):                                                            # 0x24092f8ac: innerGlow
        g = P['innerGlow']
        hdr, rad = (0.0, 0.0) if g is None else (g['hdr'], g['radius'])
        P['innerGlow'] = None if (hdr == 0 and rad == 0) else {'hdr': hdr, 'opacity': 0.0, 'radius': rad}
    if not (L & (1 << 15)):                                                            # 0x24092f904: contrastEdge
        g = P['contrastEdge']
        hdr, w = (0.0, 0.0) if g is None else (g['hdr'], g['width'])
        P['contrastEdge'] = None if (hdr == 0 and w == 0) else {'hdr': hdr, 'opacity': 0.0, 'width': w}
    if not (L & (1 << 16)):                                                            # 0x24092f95c: radiosity
        g = P['radiosity']
        sat, rad = (0.0, 0.0) if g is None else (g['saturation'], g['radius'])
        P['radiosity'] = None if (sat == 0 and rad == 0) else {'height': 0.0, 'amount': 0.0, 'saturation': sat,
                                                                 'radius': rad}
    if not (L & (1 << 18)):                                                            # 0x24092f13c
        sdr_neutral(P)
    canonicalize(P)                                                                    # sub_24092fb0c
    return P


def blur_refraction_adjust(b, r):
    """sub_24093ad78(x0 = blur, x1 = refraction): cut the blur ramp at the outer refraction amount."""
    v = r['outerAmount']
    if v == 0 or r['outerHeight'] == 0 or r['outerOpacity'] == 0:
        v = 0.0
    d = list(b['distances']); o = list(b['opacities'])
    if not (v < d[4]):                                                                 # b.pl
        return b
    EPS = 1.4901161193847656e-08
    if v < d[3]:
        lo, hi, olo, ohi = d[2], d[3], o[2], o[3]
        if abs(hi - lo) > EPS:                                                         # fabd
            t = float(F(ohi - olo)) / (hi - lo)
            s1 = F(olo + F((v - lo) * t))
            dv = v
        else:
            if hi < v: dv, s1 = hi, ohi
            else: dv, s1 = lo, olo
        o[3] = s1; d[3] = dv; d[4] = dv
    else:
        lo, hi, olo, ohi = d[3], d[4], o[3], o[4]
        if abs(hi - lo) > EPS:
            t = float(F(ohi - olo)) / (hi - lo)
            s1 = F(olo + F((v - lo) * t))
            dv = v
        else:
            if hi < v: dv, s1 = hi, ohi
            else: dv, s1 = lo, olo
        d[4] = dv; o[4] = s1
    b = dict(b); b['distances'] = tuple(d); b['opacities'] = tuple(o)
    return b


def canonicalize(P):
    """sub_24092fb0c: scale dependent fields by the visibility of their layer."""
    sh = P['shadow']
    s10 = 0.0 if (sh is None or sh['opacity'] == 0) else 1.0                            # 0x24092fb90
    eb = P['edgeBleed']
    if eb is None:
        s9 = 0.0
    else:
        s9 = 0.0 if (eb['height'] == 0 or eb['amount'] == 0) else 1.0                  # 0x24092fbbc
        if eb['opacity'] == 0:
            s9 = 0.0
    bl = P['blur']
    s8 = 0.0 if (bl is None or bl['radius'] == 0 or bl['opacity'] == 0) else 1.0      # 0x24092fbf0
    d14 = s10
    s = get(P, 'shadow', zero_shadow); s['blurRadius'] = s['blurRadius'] * d14; set_shadow(P, s)       # 0x24092fd2c
    s = get(P, 'shadow', zero_shadow); s['shadowRadius'] = s['shadowRadius'] * d14; set_shadow(P, s)   # 0x24092fe9c
    s = get(P, 'shadow', zero_shadow); s['opacity'] = F(s10 * s['opacity']); set_shadow(P, s)          # 0x240930010
    s = get(P, 'shadow', zero_shadow); s['vibrancyContribution'] = s['vibrancyContribution'] * s9      # 0x240930184
    set_shadow(P, s)
    sh = P['shadow']
    if sh is None or sh['vibrancyContribution'] == 0:                                  # 0x24093023c..
        s = get(P, 'shadow', zero_shadow); s['blurRadius'] = 0.0; set_shadow(P, s)     # 0x24093034c
    e = get(P, 'edgeBleed', zero_edgebleed); e['blurRadius'] = e['blurRadius'] * s9; set_edgebleed(P, e)  # 0x240930454
    e = get(P, 'edgeBleed', zero_edgebleed); e['opacity'] = F(s9 * e['opacity']); set_edgebleed(P, e)     # 0x24093053c
    b = get(P, 'blur', zero_blur); b['radius'] = b['radius'] * s8; set_blur(P, b)                       # 0x2409305e0
    b = get(P, 'blur', zero_blur); b['opacity'] = F(s8 * b['opacity']); set_blur(P, b)                  # 0x240930634
    b = get(P, 'blur', zero_blur)
    r = get(P, 'refraction', zero_refraction)
    set_blur(P, blur_refraction_adjust(b, r))                                                           # 0x2409306cc


def post(P, cfg, env, flags, small=None):
    """sub_240915f18. `small` = callable implementing sub_240962974 + sub_24096df60 (model/small.py);
    it is only consulted when the small path is taken."""
    if not (cfg['flags'] & (1 << 24)) and cfg['vbyte'] not in (1, 2, 0x14) and (flags & 8):
        if small is None:
            raise NotImplementedError('small path requires model/small.py')
        P = small(P, cfg, env, flags)                                                  # 0x240915f78..0x240916084
    a = post_a(P, cfg, env, flags)
    return post_b(a, cfg['layers'], flags)
