"""Render-time animation evaluation of QuartzCore 1195.17 (CAAnimation on glass layers): timing, timing
functions, interpolation, springs, keyframes, colour values. Extracted by the tint-anim teammate's animation fork
(report and captures: work/agents/tint/anim/, section "B3") and validated by validate_host.validate_anim_captures()
(301 captured values, CARenderer + fenced spy). This module merges its catiming.py and capredict.py unchanged.

AppKit side (same report, "B1/B2"): NSGlassEffectView state changes are model commits (no CAAnimation), animated
cornerRadius / tint / spacing / frame changes are per-frame model commits on a 120 Hz grid, and the only CAAnimation
is the alphaValue animator's CABasicAnimation on `opacity` (fromValue = old alpha, toValue nil, default timing
function (0.25, 0.1, 0.25, 1), fill backwards).

--- catiming.py ---
Exact re-implementations of QuartzCore 1195.17 animation-time code (double precision, same operation order).

TimingFunction::evaluate          @0x18a60227c
Timing::end_time                  @0x18a66abe0
Timing::map_parent_to_active      @0x18a8e9e20
Timing::map_active_to_local       @0x18a633ec4
Animation::map_time               @0x18a907c28

--- capredict.py ---
Predict render-time animated values exactly as QuartzCore 1195.17 computes them (see catiming.py for timing).

interpolation  PropertyAnimation::interpolate_vector @0x18a67a928: out = fma(f, to - from, from)  (fsub 0x18a67a94c, fmadd 0x18a67a950)
spring         SpringAnimation::time_function @0x18a90adec -> State::eval @0x18a6341cc (State::update @0x18a90ae54)
colours        copy_render_value @0x18a7ba384..3cc: CGColor -> sRGB (CAGetColorSpace(36)) -> (r*a, g*a, b*a, a, headroom) doubles
"""
import math
import struct
import sys

import numpy as np


def fma(a, b, c):
    """a*b + c with a single rounding (AArch64 fmadd). Uses exact rational arithmetic."""
    from fractions import Fraction
    if not all(map(math.isfinite, (a, b, c))): return a * b + c
    return float(Fraction(a) * Fraction(b) + Fraction(c))

def tf_evaluate(cp, x, eps):
    """CA::Render::TimingFunction::evaluate(const double cp[4] = {x1,y1,x2,y2}, double x, double eps)."""
    x1, y1, x2, y2 = cp
    c3 = 3.0
    d4 = x1 * c3                        # cx                                   18a602284
    dx = x2 - x1                        #                                      18a60228c
    d5 = fma(dx, c3, -d4)               # bx = dx*3 - cx   (fnmsub, fused)     18a602290
    d6 = fma(-dx, c3, 1.0)              # ax = 1 - dx*3    (fmsub, fused)      18a602298
    d16 = d6 * c3                       # 3ax           18a60229c
    d17 = d5 + d5                       # 2bx           18a6022a0
    t = x
    done = False
    for _ in range(8):                  # w8 = 8        18a6022a4
        s = fma(t, d6, d5)              # bx + t*ax     18a6022b4
        s = fma(s, t, d4)               # cx + t*(..)   18a6022b8
        s = fma(s, t, -x)               # s*t - x (fnmsub)  18a6022bc
        if abs(s) < eps: done = True; break          # b.mi         18a6022c8
        d = fma(d16, t, d17)            # 2bx + 3ax t   18a6022cc
        d = fma(d, t, d4)               # derivative    18a6022d0
        if abs(d) < 1e-06: break        # const @0x18a9833d8 = 1e-06, b.mi -> bisection
        t = t - s / d                   #               18a6022e0..e4
    if not done:
        # bisection                                        18a6022f0..
        if x < 0.0: t = 0.0
        elif x > 1.0: t = 1.0
        else:
            t0, t1, t = 0.0, 1.0, x
            for _ in range(1024):       # w8 from -1025, adds/b.hs
                s = fma(t, d6, d5); s = fma(s, t, d4); s = fma(s, t, -x)
                if abs(s) < eps: break
                if s < 0.0: t0 = t
                else: t1 = t
                t = fma(t1 - t0, 0.5, t0)
                if not (t0 < t1): break
    # y(t)                                                   18a602358..378
    e0 = y2 - y1
    e1 = fma(e0, c3, -1.0)              # 3(y2-y1) - 1
    e2 = y1 * c3                        # cy
    e0 = fma(e0, c3, -e2)               # fnmsub: e0*3 - cy = by
    e0 = fma(-t, e1, e0)                # fmsub: by - t*e1 = by + t*ay
    e0 = fma(e0, t, e2)
    return e0 * t

# CAMediaTimingFunction builtins (control points as float, CAMediaTimingFunctionPrivate=[2f][2f])
def f32(v):
    import struct
    return struct.unpack('<f', struct.pack('<f', v))[0]

def end_time(T):
    """T: dict(begin, duration, repeatCount, repeatDuration(None), speed(float32), autoreverses)."""
    if T.get('repeatDurationSet'):
        d = T['repeatDuration']
    else:
        d = T['duration'] * 2 if T.get('autoreverses') else T['duration']
        if T.get('repeatCount', 0.0) > 0.0: d = d * T['repeatCount']
    sp = T.get('speed', 1.0)
    if sp == 0.0: return math.inf
    scale = 1.0 if sp == 1.0 else float(abs(f32(1.0 / sp)))
    return d * scale + T['begin']

def map_parent_to_active(T, t):
    begin = T['begin']
    end = end_time(T)
    if not T.get('fillBackwards') and t < begin: return None
    if not T.get('fillForwards') and t > end: return None
    t1 = begin if t < begin else t
    lim = end + (-1e-06)                                   # const @0x18a983ac0 = -1e-06
    t2 = lim if t1 > lim else t1
    r = fma(t2 - begin, float(f32(T.get('speed', 1.0))), T.get('timeOffset', 0.0))
    return r if math.isfinite(r) else None

def map_active_to_local(T, t):
    d = T['duration']
    it = 0.0
    if math.isfinite(d) and not (t >= 0.0 and t < d):
        it = math.floor(t / d)
        t = fma(-it, d, t)
        if T.get('autoreverses') and (int(it) & 1):
            t = d - t
            lim = d + (-1e-06)
            t = t if t < lim else lim
    return t

def map_time(T, t, tf=None):
    """Animation::map_time: parent time -> timing-function output fraction (None = inactive)."""
    a = map_parent_to_active(T, t)
    if a is None: return None
    a = map_active_to_local(T, a)
    f = a / T['duration']
    if tf is not None:
        f = tf_evaluate(tf, f, 0.001 / T['duration'])       # const @0x18a983420 = 0.001
    return f



BUILTIN = {'default': (0.25, 0.1, 0.25, 1.0), 'linear': (0.0, 0.0, 1.0, 1.0), 'easeIn': (0.42, 0.0, 1.0, 1.0),
           'easeOut': (0.0, 0.0, 0.58, 1.0), 'easeInEaseOut': (0.42, 0.0, 0.58, 1.0)}   # table @0x18a986538 (floats; y2 = 1.0)

def tf_points(tf):
    if tf is None: return None
    p = BUILTIN[tf] if isinstance(tf, str) else tf
    return [float(f32(c)) for c in p]                      # CAMediaTimingFunctionPrivate stores float[2][2]; _getPoints widens

def timing_of(a):
    fm = a.get('fillMode', 'both')
    return dict(begin=float(a['beginTime']), duration=float(a['duration']), speed=float(a.get('speed', 1.0)),
                timeOffset=float(a.get('timeOffset', 0.0)), repeatCount=float(f32(a.get('repeatCount', 0.0))),
                autoreverses=bool(a.get('autoreverses', False)),
                fillForwards=fm in ('forwards', 'both'), fillBackwards=fm in ('backwards', 'both'))

class Spring:
    """SpringAnimation::State (update @0x18a90ae54, eval @0x18a6341cc)."""
    def __init__(self, m, k, c, v0, over=False):
        w0 = math.sqrt(k / m)                                   # fdiv, fsqrt
        s = math.sqrt(k * m)
        z = c / (s + s)                                         # fmul, fsqrt, fadd, fdiv
        self.w0, self.z, self.over = w0, z, over
        if z < 1.0:
            wd = math.sqrt(fma(-z, z, 1.0)) * w0                # fnmadd d1 = -(-1) - z*z  (fused), fsqrt, fmul
            self.wd, self.A = wd, 1.0
            self.B = fma(z, w0, -v0) / wd                       # fnmsub: z*w0 - v0 (fused), fdiv
            self.mode = 'under'
        elif over and z > 1.0:
            sq = math.sqrt(fma(z, z, -1.0))
            r = sq * w0
            d0 = fma(z, w0, v0)
            d3 = fma(sq, w0, d0)
            self.r = r
            self.A = d3 / (r + r)
            self.B = fma(sq, w0, -d0) / (r + r)
            self.mode = 'over'
        else:
            self.A, self.B = 1.0, w0 - v0
            self.mode = 'crit'
    def eval(self, t):
        if self.mode == 'under':
            e = math.exp((-(t * self.z)) * self.w0)             # fnmul d0 = -(t*z); fmul w0; exp
            x = self.wd * t
            s, c = math.sin(x), math.cos(x)                     # __sincos_stret
            d = fma(c, self.A, s * self.B)                      # fmul sin*B; fmadd cos*A + that
            return 1.0 - d * e
        if self.mode == 'over':
            e1 = math.exp(-(t * fma(self.w0, self.z, self.r)))
            e2 = math.exp(fma(-self.w0, self.z, self.r) * t)
            return 1.0 - fma(e1, self.A, e2 * self.B)
        d9 = fma(self.B, t, self.A)
        return 1.0 - math.exp(-(t * self.w0)) * d9

def fraction(a, t):
    """Local fraction given to PropertyAnimation::set (vtable+0xa8 time_function of Animation::map_time's output)."""
    T = timing_of(a)
    act = map_parent_to_active(T, t)
    if act is None: return None
    loc = map_active_to_local(T, act)
    f = loc / T['duration']
    cls = a.get('class', 'basic')
    tfp = tf_points(a.get('tf'))
    if tfp is not None:
        f = tf_evaluate(tfp, f, 0.001 / T['duration'])
    if cls == 'spring':
        sp = Spring(a.get('mass', 1.0), a.get('stiffness', 100.0), a.get('damping', 10.0), a.get('velocity', 0.0), a.get('allowsOverdamping', False))
        f = sp.eval(T['duration'] * f)                          # SpringAnimation::time_function: fmul duration, fraction
    return f

def interp(fr, to, f):
    return [fma(f, b - a, a) for a, b in zip(fr, to)]

def color_render(c):
    """copy_render_value CGColor branch: sRGB components (the inputs here are already sRGB-representable),
    premultiplied in double, plus the 5th component (CGColor headroom, float -> double)."""
    r, g, b, al = [float(x) for x in c]
    return [r * al, g * al, b * al, al, 0.0]

def value_vec(v):
    if isinstance(v, dict):
        if 'color' in v: return color_render(v['color'])
        if 'matrix' in v: return [float(f32(x)) for x in v['matrix']]
        if 'size' in v: return [float(x) for x in v['size']]
    return [float(v)]

def keyframe_value(a, t, values):
    """KeyframeAnimation::apply @0x18a90b1b4 for scalar values, calculationMode linear/discrete (paced/cubic not modelled).
    keyframe_for_time @0x18a6aeeec, segment fraction 0x18a90b298..2b8, per-segment timing function eps = 1/(duration*1000)
    (0x18a90b2e8..320, const @0x18a9834f0 = 1000.0)."""
    T = timing_of(a)
    act = map_parent_to_active(T, t)
    if act is None: return None
    loc = map_active_to_local(T, act)
    x = loc / T['duration']
    tfp = tf_points(a.get('tf'))
    if tfp is not None: x = tf_evaluate(tfp, x, 0.001 / T['duration'])
    mode = {'discrete': 0, 'linear': 1, 'paced': 2, 'cubic': 3, 'cubicPaced': 4}[a.get('calculationMode', 'linear')]
    kt = a.get('keyTimes')
    n_vals = len(values)
    if kt:
        kt = [float(k) for k in kt]
        i = 1
        while i < len(kt) - 1 and not (kt[i] > x): i += 1
        seg = i - 1; k0, k1 = kt[seg], kt[i]
    else:
        n = n_vals - (1 if mode != 0 else 0)
        inv = 1.0 / n
        tc = min(max(x, 0.0), 1.0) if x == x else x
        fl = math.floor(tc * n)
        seg = int(fl)
        k0 = inv * fl; k1 = fma(inv, fl, inv)
    u = (x - k0) / (k1 - k0)
    u = 1.0 if u > 1.0 else u
    u = 0.0 if u < 0.0 else u
    if mode == 0: u = 0.0
    tfs = a.get('tfs')
    if tfs and mode not in (2, 4) and 0 <= seg < len(tfs):
        u = tf_evaluate(tf_points(tfs[seg]), u, 1.0 / (T['duration'] * 1000.0))
    s0 = min(seg, n_vals - 1); s1 = min(seg + 1, n_vals - 1)
    return fma(u, values[s1] - values[s0], values[s0])
