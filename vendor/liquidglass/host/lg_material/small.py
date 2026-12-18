"""Small (adaptive, luminance-driven) glass adjustment used by post (sub_240915f18) when flags bit 3 is set.

R = sub_240962974(cfg, env, flags & ~0x1380):  small spec S from sub_24096231c (key) / sub_2409627a4 (not key) /
    sub_2409625a4 (kind 0x13), then sub_24094dab8(cfg, env, flags', S) -> R
apply(P) = sub_24096df60(P, env; R) unless flags bit 11 (0x800)

Layout of S/R (0x55 bytes): +0x00 CLM<Float,Float> faceFillOpacity (in lo/hi, out lo/hi, reverse +0x10,
upperMaxInputResult Float? +0x14/+0x18, upperMaxInputTransition Float? +0x1c/+0x20), +0x24 minBlack, +0x28 blackOffset,
+0x2c maxWhite, +0x30 whiteOffset, +0x34 CLM<Float,Float> shadowFillOpacity (same layout).
"""
import copy, math
from .pstruct import F, set_shadow

EPS = 1.4901161193847656e-08


def clm_ff(m, x):
    """ClampedLinearMap<Float,Float>.callAsFunction, sub_24093fc50 (x is a float32)."""
    lo, hi = m['in']
    w = math.sqrt(F(F(hi - lo) * F(hi - lo)))
    t = 0.0
    if w > EPS:
        a = math.sqrt(F(F(x - lo) * F(x - lo)))
        t = (-a if x < lo else a) / w
    if m['upTrans'] is None or m['upResult'] is None or not (t > 1.0):
        s = (1.0 - t) if m['reverse'] else t
        s = 1.0 if s > 1.0 else s
        s = s if s >= 0.0 else 0.0
        olo, ohi = m['out']
        return F(olo + F(F(ohi - olo) * F(s)))
    up = m['upResult']
    tr = F(hi + m['upTrans'])
    if hi > tr:
        raise ValueError('trap 0x24093fde8')
    w2 = math.sqrt(F(F(tr - hi) * F(tr - hi)))
    t2 = 0.0
    if w2 > EPS:
        a = math.sqrt(F(F(x - hi) * F(x - hi)))
        t2 = (-a if x < hi else a) / w2
    if not m['reverse']:
        ohi = m['out'][1]
        if ohi > up:
            raise ValueError('trap 0x24093fdec')
        s = 1.0 if t2 > 1.0 else t2
        s = s if t2 >= 0.0 else 0.0
        s = (s * s) * (3.0 - (s + s))
        return F(ohi + F(F(up - ohi) * F(s)))
    olo = m['out'][0]
    if up > olo:
        raise ValueError('trap 0x24093fdf0')
    s0 = 1.0 - t2
    s = 1.0 if s0 > 1.0 else s0
    s = s if s0 >= 0.0 else 0.0
    s = (s * s) * (3.0 - (s + s))
    return F(up + F(F(olo - up) * F(s)))


def _clm(inr, outr, rev, up=None, tr=None):
    return {'in': (F(inr[0]), F(inr[1])), 'out': (F(outr[0]), F(outr[1])), 'reverse': rev,
            'upResult': None if up is None else F(up), 'upTrans': None if tr is None else F(tr)}


def small_spec_key(cfg, env):
    """sub_24096231c. cfg+0xe byte (`b0e`) and env.colorScheme select the face-fill map and offsets."""
    b0e = cfg['b0e']
    w9 = (b0e - 1) & 0xffffffff
    dark = env['colorScheme'] == 1                                         # == ColorScheme (0x240962410)
    if dark:                                                               # 0x240962438
        lo2 = w9 < 2
        black_off = F(-0.2) if lo2 else F(-0.15)                           # 0xbe4ccccd / 0xbe19999a
        out_hi = 0.0 if lo2 else 0.5
        out_lo = 0.0 if lo2 else 0.25
        clm1 = _clm((0.0, F(0.7)), (out_lo, out_hi), False)                # d1 = [0x2409b0348] = (0, 0.7)
        max_white = F(0.9)                                                 # 0x3f666666
    else:
        inr = (F(0.3), 1.0)                                                # [0x2409b6628]
        if w9 > 1:                                                         # 0x2409624dc
            black_off, max_white = F(-0.15), F(1.03)                       # [0x2409b6620]
            clm1 = _clm(inr, (0.25, F(0.6)), True)
        else:                                                              # 0x2409624a0: frost reduced / none
            black_off, max_white = F(-0.2), F(1.03)                        # [0x2409b6630]
            pk = env.get('pocketDarkening')                                # Environment.pocketParameters (+0x100):
            x = 0.0 if pk is None else F(pk)                               #   Float at +0, tags +4 (Float?) / +5 (?)
            clm1 = _clm(inr, (x, x), True)                                 # 0x240962580 (NaN -> brk)
    white_off = F(0.45)                                                    # [0x2409b6640] = (0.45, 0.4, 0.95, 0.18)
    clm2 = _clm((F(0.4), F(0.95)), (F(0.18), F(0.3)), True, F(0.05), F(0.01))   # +0x40 0.3, +0x44 rev, 0.05, 0.01
    return {'faceFill': clm1, 'minBlack': F(0.1), 'blackOffset': black_off, 'maxWhite': max_white,
            'whiteOffset': white_off, 'shadowFill': clm2}


def small_spec_nokey(cfg, env):
    """sub_2409627a4: key spec with offsets moved by 0.05 (dark: +0.05, light: -0.05) and maxWhite 0.9/0.97."""
    S = small_spec_key(cfg, env)
    dark = env['colorScheme'] == 1
    d = F(0.05) if dark else F(-0.05)
    S['blackOffset'] = F(S['blackOffset'] + d)                             # 0x240962928
    S['whiteOffset'] = F(S['whiteOffset'] + d)                             # 0x240962900
    S['maxWhite'] = F(0.9) if dark else F(0.97)                            # 0x240962924 (0x3f666666 / 0x3f7851ec)
    S['minBlack'] = F(0.1)
    return S


def small_spec_menu(cfg, env):
    """sub_2409625a4 (kind 0x13): key spec with faceFill CLM (in (lo, 1), out (a, a), not reversed; lo/a = 0/0 dark,
    0.3/0.04 light) and (minBlack, blackOffset, maxWhite, whiteOffset) from 0x2409b6660 (dark) / 0x2409b6650 (light)."""
    S = small_spec_key(cfg, env)
    dark = env['colorScheme'] == 1
    a = 0.0 if dark else F(0.04)                                           # 0x2409626d0 (0x3d23d70a)
    lo = 0.0 if dark else F(0.3)                                           # 0x2409626e4 (0x3e99999a)
    S['faceFill'] = _clm((lo, 1.0), (a, a), False)
    q = (F(0.07), F(-0.1), F(0.8), F(0.3)) if dark else (F(0.3), F(-0.2), F(0.97), F(0.55))
    S['minBlack'], S['blackOffset'], S['maxWhite'], S['whiteOffset'] = q
    return S


def small_eval(cfg, env, flags, S):
    """sub_24094dab8(cfg, env, flags', S) -> R."""
    c = cfg['flags']
    R = copy.deepcopy(S)
    mb, bo, mw, wo = S['minBlack'], S['blackOffset'], S['maxWhite'], S['whiteOffset']
    dark = env['colorScheme'] == 1
    if (c & 0x10) and not (flags & 0x80):                                  # 0x24094db8c / 0x24094db90
        s8 = F(0.2) if dark else F(0.9)
        s13 = F(0.7) if dark else F(1.4)
        s14 = F(-0.3) if dark else float.fromhex('0x1.9999980000000p-2')    # 0xbe99999a / 0x3ecccccc
        R['shadowFill'] = dict(R['shadowFill']); R['shadowFill']['out'] = (F(0.45), F(0.45))
        bo, wo, mb, mw = -1.0, 1.0, s8, s8
        if (c & 8) and not (flags & 0x100):
            mw = s14 if dark else mw
            mb = mb if dark else s13
    elif (c & 8) and not (flags & 0x100):                                  # 0x24094dc88
        s13 = F(mb + 0.5); s14 = F(mw + F(-0.5))
        mw = s14 if dark else mw
        mb = mb if dark else s13
    R['minBlack'], R['blackOffset'], R['maxWhite'], R['whiteOffset'] = mb, bo, mw, wo
    return R


def small_R(cfg, env, flags2):
    """sub_240962974 (flags2 = flags & ~0x1380)."""
    if not (flags2 & 2):
        S = small_spec_key(cfg, env)
    elif (cfg['flags'] & 6) == 2:
        S = small_spec_key(cfg, env)
    elif ((cfg['u40'] >> 38) & 3) == 3 and (cfg['u40'] & 0xffffffffff) == 0xc000000000 and cfg['kind'] == 0x13:
        S = small_spec_menu(cfg, env)
    else:
        S = small_spec_nokey(cfg, env)
    return small_eval(cfg, env, flags2, S)


def small_apply(P, env, R):
    """sub_24096df60."""
    P = copy.deepcopy(P)
    lum = env['luminance']
    if lum is None:
        return P
    l = F(min(lum, 1.0)) if not math.isnan(lum) else 1.0                  # fminnm
    a = clm_ff(R['faceFill'], l)
    b1 = F(l + R['blackOffset']); black = R['minBlack'] if b1 <= R['minBlack'] else b1
    w1 = F(l + R['whiteOffset']); white = R['maxWhite'] if R['maxWhite'] < w1 else w1
    from .pstruct import zero_face
    f = zero_face() if P['faceEffects'] is None else P['faceEffects']
    y = f['ycc']
    if y['normalFill'] is not None:
        nf = y['normalFill']; y['normalFill'] = (nf[0], nf[1], nf[2], a)
    # The three optional-parameter setters canonicalize zero to nil between
    # updates. Nil normalFill remains nil, while white/black can create a face
    # from the zero value even when the incoming face itself was absent.
    y['white'] = white
    y['black'] = black
    P['faceEffects'] = None if (f['opacity'] == 0 and y['black'] == 0 and y['white'] == 0 and y['saturation'] == 0
                               and y['normalFill'] is None and y['dodgeFill'] is None and y['burnFill'] is None) else f
    sa = clm_ff(R['shadowFill'], l)
    s = P['shadow']
    if s is not None:
        s = copy.deepcopy(s)
        nf = s['ycc']['normalFill']
        if nf is not None:
            s['ycc']['normalFill'] = (nf[0], nf[1], nf[2], sa)
        set_shadow(P, s)
    return P


def small_path(P, cfg, env, flags):
    """post (sub_240915f18) lines 0x240915f78..0x240916084 when flags bit 3 is set."""
    R = small_R(cfg, env, flags & ~0x1380)
    if flags & 0x800:
        return copy.deepcopy(P)
    return small_apply(P, env, R)
