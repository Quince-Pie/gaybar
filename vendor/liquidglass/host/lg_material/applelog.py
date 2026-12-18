"""Bit-exact port of Apple libsystem_m `log` (double), macOS 26.6.1 25G76 arm64: unslid 0x1902b4180 (slid 0x199b80180,
slide 0x98cc000).

Evidence (work/agents/gpu_tuning/applelog/):
  log_dis.txt              lldb `disassemble -n log` in a running process
  log_tables.txt           `memory read` of the constants (+336..+376: inf, exponent offset, mask, ln2 hi/lo) and of the
                           table at adrp+0xf90 (slid 0x199badf90 = unslid 0x1902e1f90): 6 polynomial coefficients,
                           then 129 entries x 32 bytes {c, log_hi, log_lo, 0}  -> applelog_tables.json
  applelog.c               C twin (same algorithm, -ffp-contract=off, explicit fma() where the original fuses)
  logcheck_system.txt      C twin == system log (Mac) for every x = 2*((double)o - 0.005), o float32 in (0.005, 0.505)
                           (56,455,332 inputs, the whole domain of sub_24092782c) + 460,576 strided positive doubles
  logcheck_quad.txt        Apple log != correctly rounded log (quad reference) for 23,447 of those 56,455,332 inputs
  pycheck.txt              this Python port == the C twin for all 56,455,332 domain inputs
Apple's log is therefore NOT correctly rounded on the reachable domain; model/layers.libm_log uses this port.
"""
import json, math, os, struct

_T = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'applelog_tables.json')))


def _d(u):
    return struct.unpack('<d', struct.pack('<Q', u & 0xffffffffffffffff))[0]


def _u(d):
    return struct.unpack('<Q', struct.pack('<d', d))[0]


_P = [_d(u) for u in _T['poly_u64']]
_E = [(_d(e[0]), _d(e[1]), _d(e[2])) for e in _T['table_u64']]
_KOFF, _MASK = _T['C_K_OFFSET'], _T['MASK']
_LN2_HI, _LN2_LO, _INF = _d(_T['LN2_HI']), _d(_T['LN2_LO']), _d(_T['INF'])
_M64 = 0xffffffffffffffff


def log(x):
    """Apple log(x) (double -> double); literal transcription, offsets refer to the function start."""
    x = float(x)
    ix = _u(x)
    if ((ix - 0x0010000000000000) & _M64) >= 0x7fe0000000000000:     # +20..+32 b.hs +248
        if x != x: return x                                         # +252 b.vs
        if x == 0.0: return float('-inf')                           # +316 -1/0
        if x < 0.0: return _INF - _INF                              # +300 inf - inf (NaN)
        if ((ix - 0x0010000000000000) & _M64) >> 63 == 0: return x  # +264 tst x2; b.pl (+inf)
        t = _d(ix | 0x3ff0000000000000) - 1.0                       # +272..+280 subnormal rescale
        ix = (_u(t) + 0xc020000000000000) & _M64                    # +284..+292
    s = (_KOFF + ix) & _M64                                         # +36..+44 asr #52
    k = (s - (1 << 64) if s >> 63 else s) >> 52
    mant = ix & 0xfffffffffffff                                     # +52
    idx = (mant + 0x100000000000) >> 45                             # +56..+60
    m = _d(mant | 0x3ff0000000000000)                               # +64..+72
    c, hi, lo = _E[idx]                                             # +92..+96, +144/+188
    r = math.fma(m, c, -1.0)                                        # +100 fnmsub d1, d0, d2, d1
    p16 = math.fma(r, _P[1], _P[0])                                 # +104
    p19 = r + _P[3]                                                 # +108
    p21 = r + _P[5]                                                 # +112
    r2 = r * r                                                      # +116
    p18 = math.fma(r, p19, _P[2])                                   # +120
    p20 = math.fma(r, p21, _P[4])                                   # +124
    q = r2 * p16; q = q * p18; q = q * p20                          # +128..+136
    if k != 0:                                                      # +140 cbz x3
        dk = float(k)                                               # +152 scvtf
        lo = math.fma(dk, _LN2_LO, lo)                              # +160
        hi = math.fma(dk, _LN2_HI, hi)                              # +164
        lo = lo + q                                                 # +168
        return hi + (r + lo)                                        # +172..+176
    p = c * m                                                       # +196
    d6 = p - 1.0                                                    # +204
    e = math.fma(c, m, -p)                                          # +208 fnmsub d5, d2, d0, d5
    rh = _d(_u(d6) & _MASK)                                         # +212 and.8b
    t = e + (d6 - rh)                                               # +216..+220
    res = rh + hi                                                   # +224
    t = t + lo                                                      # +228
    t = t + q                                                       # +232
    return res + t                                                  # +236
