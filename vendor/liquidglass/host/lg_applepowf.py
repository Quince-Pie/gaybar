"""Bit-exact port of Apple libm powf (extracted by the tint-anim teammate, work/agents/tint/tintmatrix/applepowf.py;
report work/reports/tint_matrix.md section 6). Bit-exact port of Apple libsystem_m `powf` (macOS 26.6.1 25G76, arm64; unslid @0x1902b4ea0).

Evidence: disassembly dis/libm_powf.s (lldb `disassemble -n powf`), tables dumped from the running process
(dis/libm_powf_tables.txt -> powf_tables.json): log table __TEXT.__const 0x1902e1790 (128 x {invc, logc}),
exp2 table 0x1902e0b40 (128 x u64), log2 polynomial A @0x1902e1770, exp2 polynomial C @0x1902e0b30, clamp
@0x1902b5110, OFF 0x3f338000 (+608), y-special threshold 0x7f7fffff (+604).
The same algorithm in C (mac/powfport.c) equals the system powf for every normal float x in [1.2e-38, 64) with
y = 2.4f, 1/2.4f (0x3ed55555), 1/3f (0x3eaaaaab), 3, 0.5 (1,107,121,378 inputs each, 0 mismatches).
Apple's powf is NOT correctly rounded (0.62% of x differ from (float)pow((double)x, 2.4) on [0.05, 8)), so a
correctly rounded powf does not reproduce SwiftUI's colour conversions.

The complete input dispatch is transcribed from the same disassembly (+16..+596), including signed zeros,
subnormals, negative bases, infinities and NaNs. powf_bits preserves input/output float32 NaN payloads; powf
accepts Python numbers rounded to float32. This models result bits under the reference default floating-point
environment (round-to-nearest, denormals enabled), not the caller's floating-point exception flags.
"""
import json, math, os, struct

_T = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'lg_powf_tables.json')))
def _d(u): return struct.unpack('<d', struct.pack('<Q', u))[0]
_LOG = [(_d(_T['log_table_u64'][2 * i]), _d(_T['log_table_u64'][2 * i + 1])) for i in range(128)]
_EXP = _T['exp_table_u64']
_A = [_d(u) for u in _T['A_u64']]
_C = [_d(u) for u in _T['C_u64']]
_HI, _LO = (_d(u) for u in _T['clamp_u64'])

def f32(x):
    try:
        return struct.unpack('<f', struct.pack('<f', x))[0]
    except OverflowError:
        return math.copysign(math.inf, x)

def f2u(x): return struct.unpack('<I', struct.pack('<f', x))[0]
def u2f(u): return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]

def _round_away(x):
    """frinta / fcvtas: round to nearest, ties away from zero."""
    t = math.trunc(x)
    f = x - t                      # exact for doubles
    if f >= 0.5: t += 1
    elif f <= -0.5: t -= 1
    return t

def powf(x, y):
    """Apple's result for two values converted to float32; see powf_bits for raw NaNs."""
    return u2f(powf_bits(f2u(f32(x)), f2u(f32(y))))


def _quiet_nan(bits: int) -> int:
    return bits | 0x00400000 if (bits & 0x7fffffff) > 0x7f800000 else bits


def powf_bits(ix: int, iy: int) -> int:
    """Transcribe powf's AArch64 branches on raw binary32 inputs and return raw result bits.

    Input order matters: x==1 returns before inspecting y; y==1 multiplies x by one, quieting a NaN;
    other y-NaNs take precedence over x-NaNs. Addresses below are offsets from powf @0x1902b4ea0.
    """
    if not 0 <= ix <= 0xffffffff or not 0 <= iy <= 0xffffffff:
        raise ValueError('powf_bits inputs must be unsigned 32-bit integers')
    if ix == 0x3f800000:                                    # +16..20
        return ix
    if iy == 0x3f800000:                                    # +24..28 -> +548, fmul x,1
        return _quiet_nan(ix)
    ax, ay = ix & 0x7fffffff, iy & 0x7fffffff
    if ay == 0:                                            # +48..60, +268..272 -> +564
        return 0x3f800000
    if ay > 0x7f800000:                                     # +268 -> +544, fmul y,1
        return _quiet_nan(iy)
    if ay == 0x7f800000:                                    # +276..332
        if ax > 0x7f800000:
            return _quiet_nan(ix)
        if ax == 0x3f800000:
            return 0x3f800000
        return 0x7f800000 if ((ax > 0x3f800000) != bool(iy & 0x80000000)) else 0
    y = u2f(iy)
    if ax == 0 or ax >= 0x7f800000:                         # +336..352 -> +464
        if ax > 0x7f800000:                                 # +464 -> +548
            return _quiet_nan(ix)
        odd = ay >= 0x3f800000 and ay < 0x4b800000 and y == math.trunc(y) and (int(y) & 1)
        sign = (ix & 0x80000000) if odd else 0               # +468..520: keep sign only for odd integers
        magnitude = ax
        if iy & 0x80000000:                                 # +524..532: reciprocal
            magnitude = 0x7f800000 if ax == 0 else 0
        return sign | magnitude
    sign = 0
    if ix & 0x80000000:                                     # +356..432
        bounded_y = u2f(min(ay, 0x4b800000))
        if ay < 0x3f800000 or bounded_y != math.trunc(bounded_y):
            return 0x7fc00000                               # +580..588: infinity - infinity
        sign = (int(bounded_y) & 1) << 31
        ix = ax
    if ix < 0x00800000:                                     # +436..460, bit normalization of subnormal x
        ix = (f2u(f32(u2f(ix | 0x3f800000) - 1.0)) - 0x3f000000) & 0xffffffff
    tmp = (ix - _T['OFF']) & 0xffffffff
    i = (tmp >> 16) & 0x7f                                  # ubfx w3, w2, #16, #7
    top = tmp & 0xff800000
    iz = (ix - top) & 0xffffffff
    k = (top - (1 << 32) if top >= 1 << 31 else top) >> 16 # asr w2, w2, #16
    invc, logc = _LOG[i]
    z = u2f(iz)
    r = math.fma(z, invc, -1.0)                             # fnmsub d0, d2, d0, d3
    y0 = logc + float(k)                                    # fadd d7, d7, d2
    r2 = r * r
    p = math.fma(r, _A[0], _A[1])
    q = math.fma(r, _A[2], _A[3])
    p = math.fma(p, r2, q)
    l = math.fma(p, r, y0)
    yl = y * l                                              # fmul d3, d1, d0 (y widened)
    yl = min(yl, _HI); yl = max(yl, _LO)                    # fmin / fmax
    ki = _round_away(yl)
    kd = float(ki)
    rr = yl - kd
    t = (_EXP[ki & 0x7f] + (ki << 45)) & 0xffffffffffffffff
    s = _d(t)
    pe = math.fma(_C[0], rr, _C[1])
    pe = pe * rr
    return f2u(f32(math.fma(pe, s, s))) ^ sign                # +248..256: narrow, then XOR the saved sign
