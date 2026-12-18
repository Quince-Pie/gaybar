"""SpecV1 evaluation = DesignLibrary sub_240946344 (and helpers), transcribed from the arm64e machine code.
Doubles are Python floats; Swift Float fields use numpy.float32 with the same operation order as the code."""
import math
import numpy as np
F = np.float32
EPS = 1.4901161193847656e-08          # 0x3e50000000000000 (sub_24093fdf4 @0x24093fe08)
D48 = 48.0                            # 0x4048000000000000 default dimension

def _t(x, lo, hi):
    # normalised position; |a| is computed as fsqrt(a*a) (sub_24093fdf4 0x24093fdf8..0x24093fe30)
    w = math.sqrt((hi - lo) * (hi - lo))
    if not (w > EPS): return 0.0
    a = math.sqrt((x - lo) * (x - lo))
    a = -a if x < lo else a
    return a / w

def _clamp01(t):
    # fcmp t,1 ; fcsel 1 if gt ; fcmp t,0 ; fcsel (.. if ge else 0)
    s = 1.0 if t > 1.0 else t
    return s if t >= 0.0 else 0.0

def _smooth(s):
    return (s * s) * (3.0 - (s + s))

def clm_d(m, x):
    """ClampedLinearMap<CGFloat,CGFloat> (sub_24093fdf4). m: dict from dlstructs.clm_dd."""
    lo, hi = m['inputRange']
    olo, ohi = m['outputRange']
    t = _t(x, lo, hi)
    if m['upperMaxInputTransition'] is None or m['upperMaxInputResult'] is None or t <= 1.0:
        s = (1.0 - t) if m['reverseOutput'] & 1 else t
        s = _clamp01(s)
        return olo + (ohi - olo) * s
    # upper transition (0x24093fe58..): smoothstep from ohi (or olo when reversed) to upperMaxInputResult
    up = m['upperMaxInputResult']; tr = hi + m['upperMaxInputTransition']
    t2 = _t(x, hi, tr)
    if not (m['reverseOutput'] & 1):
        s = _smooth(_clamp01(t2))
        return ohi + (up - ohi) * s
    s = _smooth(_clamp01(1.0 - t2))
    return up + (olo - up) * s

def clm_f(m, x):
    """ClampedLinearMap<CGFloat,Float> (sub_24093ff88): lo + (hi-lo)*Float(s) in float32."""
    lo, hi = m['inputRange']
    olo, ohi = F(m['outputRange'][0]), F(m['outputRange'][1])
    t = _t(x, lo, hi)
    if m['upperMaxInputTransition'] is None or m['upperMaxInputResult'] is None or t <= 1.0:
        s = (1.0 - t) if m['reverseOutput'] & 1 else t
        s = _clamp01(s)
        return F(olo + F(ohi - olo) * F(s))
    up = F(m['upperMaxInputResult']); tr = hi + m['upperMaxInputTransition']
    t2 = _t(x, hi, tr)
    if not (m['reverseOutput'] & 1):
        s = _smooth(_clamp01(t2))
        return F(ohi + F(up - ohi) * F(s))
    s = _smooth(_clamp01(1.0 - t2))
    return F(up + F(olo - up) * F(s))

def dims_D(env):
    """mdla ?? md ?? 48 (Dimensions nil -> 48)."""
    d = env['dimensions']
    if d is None: return D48
    if d['mdla'] is not None: return d['mdla']
    return d['md'] if d['md'] is not None else D48

def dims_md(env):
    d = env['dimensions']
    if d is None or d['md'] is None: return D48
    return d['md']

def distance(env, value, kind):
    """SpecV1.Blur.Distance (sub_24094626c): fixed / minDistance / minDistanceOfLargestArea."""
    if kind == 0: return value
    if kind == 1: return dims_md(env) * value
    return dims_D(env) * value

def eval_refraction(sr, env):
    """sub_240947508."""
    D1 = dims_md(env) if env['dimensions'] is not None else D48
    ih = sr['normalizedInnerHeight'] * D1
    ia = sr['normalizedInnerAmount'] * D1
    ihl, ihh = sr['innerHeightRange']; ial, iah = sr['innerAmountRange']
    ih = ih if ih >= ihl else ihl       # fcmge / bit
    ia = ia if ia >= ial else ial
    ih = ihh if ih > ihh else ih        # fcmgt / bif
    ia = iah if ia > iah else ia
    D2 = dims_D(env)
    oh = sr['normalizedOuterHeight'] * D2
    oa = D2 * sr['normalizedOuterAmount']
    return {'innerHeight': ih, 'innerAmount': ia, 'outerHeight': oh, 'outerAmount': oa,
            'outerDistances': (-1.0, env['pixelLength'] + -1.0), 'outerOpacity': F(sr['outerOpacity'])}

def eval_edgebleed(se, env):
    """sub_240947644."""
    D = dims_D(env)
    amount = se['normalizedAmount'] * D
    height = se['normalizedHeight'] * D
    br = se['normalizedBlurRadius'] * D
    mx = se['maxBlurRadius']
    br = br if br < mx else mx
    return {'amount': amount, 'height': height, 'blurRadius': br, 'opacity': clm_f(se['opacity'], D),
            'distances': (F(1.0), F(0.0)), 'ycc': se['ycc'], 'useDarkenBlending': se['useDarkenBlending']}

def eval_highlights(sh, env):
    """sub_240945e44."""
    D = dims_D(env)
    def iom(m):
        # IndexOrMap: tag 1 = clampedLinear (dlstructs 'raw_clm' / model/specdec.py 'clm'), else constant
        if m['tag'] == 1: return clm_d(m['raw_clm'] if 'raw_clm' in m else m['clm'], D)
        return m['const']
    spread = iom(sh['spread'])
    kh = iom(sh['keyHeight']); fh = iom(sh['fillHeight'])
    def spec(h, op, ycc, off):
        return {'height': h, 'opacity': F(op), 'spread': spread, 'curvature': sh['curvature'], 'amount': sh['amount'],
                'ycc': ycc, 'offset': off}
    return {'hdr': F(sh['white']), 'inset': 0.0,
            'key': spec(kh, sh['keyOpacity'], sh['keyYCC'], sh['keyOffset']),
            'fill': spec(fh, sh['fillOpacity'], sh['fillYCC'], sh['fillOffset'])}

SDR_MAP = {'inputRange': (48.0, 160.0), 'outputRange': (0.07999999821186066, 0.23999999463558197), 'reverseOutput': 0,
           'upperMaxInputResult': None, 'upperMaxInputTransition': None}     # built at sub_2409454b4 from 0x2409b4f00/0x2409b4f10

def eval_sdr(env):
    """sub_2409454b4."""
    D = dims_D(env)
    pl = env['pixelLength']
    return {'headroomTransitionPoint': F(1.2), 'shadowOpacityShift': clm_f(SDR_MAP, D), 'faceDimming':
            {'whitePointShift': F(0.97), 'distances': (pl * -2.0, -pl)}}

def eval_spec(spec, env):
    """sub_240946344 (first-pass: fields that feed the layer tree)."""
    D = dims_D(env)
    ss = spec['shadow']
    shadow = {'offset': ss['offset'], 'amount': min(ss['normalizedAmount'] * D, 75.0) if not math.isnan(ss['normalizedAmount'] * D) else 75.0,
              'height': ss['normalizedHeight'] * D, 'inset': 0.0, 'blurRadius': ss['blurRadius'],
              'shadowRadius': ss['shadowRadius'], 'ycc': ss['ycc'], 'opacity': clm_f(ss['opacity'], D),
              'vibrancyContribution': clm_d(ss['vibrancyContribution'], D)}
    sb = spec['blur']
    r = clm_d(sb['blurRadius'], D)
    blur = {'radius': r + r, 'distances': tuple(distance(env, x['value'], x['kind']) for x in sb['distances']),
            'opacities': tuple(F(x) for x in sb['opacities']), 'opacity': F(sb['opacity'])}
    return {'backdropScale': F(spec['backdropScale']), 'shadow': shadow, 'blur': blur,
            'refraction': eval_refraction(spec['refraction'], env), 'faceEffects': spec['faceEffect'],
            'edgeBleed': eval_edgebleed(spec['edgeBleed'], env), 'highlights': eval_highlights(spec['highlights'], env),
            'sdrAdjustment': eval_sdr(env)}
