"""Apple libsystem_m trig and QuartzCore's global-light transform, M1/macOS26.6.1.

Source identities/table bytes accompany lg_trig_tables.json. Numeric results
match the reference default floating-point environment; exception flags are
not exported. No Apple library is used by this portable implementation.
"""
import json
import math
from pathlib import Path
import struct

import numpy as np

_TABLES = json.loads(Path(__file__).with_name("lg_trig_tables.json").read_text())
_D = lambda bits: struct.unpack("<d", struct.pack("<Q", bits))[0]
_F = lambda bits: np.uint32(bits).view(np.float32)
_A = [_D(bits) for bits in _TABLES["atan_u64"]]
_S = _TABLES["sincos_u32"]
_R = [_D(bits) for bits in _TABLES["sincos_reduce_u64"]]
_P = [_D(bits) for bits in _TABLES["sincos_poly_u64"]]
_C = [_D(bits) for bits in _TABLES["scalar_u64"]]


def _add32(a, b):
    from lg_host import fma32
    return fma32(np.float32(1.0), np.float32(b), np.float32(a))


def _sub32(a, b):
    from lg_host import fma32
    return fma32(np.float32(-1.0), np.float32(b), np.float32(a))


def _atan_poly(r):
    """0x1902b874c..8788; preserve the vector lanes and every rounding."""
    z = r * r
    p = [math.fma(z + _A[lane], z, _A[2 + lane]) for lane in (0, 1)]
    q = [math.fma(z + _A[4 + lane], z, _A[6 + lane]) for lane in (0, 1)]
    products = [p[lane] * q[lane] for lane in (0, 1)]
    return (products[0] * _A[8]) * (products[1] * r)


def atan2f(y, x):
    """Complete _atan2f0x1902b8720..8930, including its biased pi threshold."""
    y, x = np.float32(y), np.float32(x)
    if y < x:
        if -x >= y:
            if -x == y:
                result = _A[18]
            else:
                result = _A[13] - _atan_poly(float(x) / float(y))
        else:
            result = _atan_poly(float(y) / float(x))
    elif y == x:
        if y < 0.0:
            result = _A[16]
        elif y != 0.0:
            result = _A[17]
        elif not int(x.view(np.uint32)) & 0x80000000:
            return float(y)
        else:
            result = -_A[14] if int(y.view(np.uint32)) & 0x80000000 else _A[14]
    elif math.isnan(y) or math.isnan(x):
        return float(_add32(y, x))  # Original FADD, y operand first.
    elif -x >= y:
        if -x == y:
            result = _A[15]
        else:
            r = float(y) / float(x)
            negative = bool(int(y.view(np.uint32)) & 0x80000000)
            if abs(r) < _A[9]:
                result = -_A[14] if negative else _A[14]
            else:
                result = _atan_poly(r) + _A[11 if negative else 10]
    else:
        result = _A[12] - _atan_poly(float(x) / float(y))
    return float(np.float32(result))


def sincosf(angle):
    """Complete __sincosf_stret0x1902b62c4..63e8; returns (sin, cos)."""
    from lg_host import fma32, _arm_mul32
    angle = np.float32(angle)
    magnitude = int(angle.view(np.uint32)) & 0x7fffffff
    if magnitude >= _S[1]:
        if magnitude >= _S[0]:
            invalid = _sub32(angle, angle)
            return float(invalid), float(invalid)
        doubled = float(angle) + float(angle)
        index = (magnitude >> 24) - 0x40
        high = doubled * _R[index * 2]
        low = doubled * _R[index * 2 + 1]
        quadrant = round(high)  # FCVTNS and FRINTN; table-reduced range fits int64.
        reduced = (high - float(quadrant)) + low
    elif magnitude < _S[4]:
        scale, inverse = _F(_S[6]), _F(_S[5])
        cosine = _arm_mul32(_sub32(scale, abs(angle)), inverse)
        sine = _arm_mul32(fma32(angle, scale, angle), inverse)
        return float(sine), float(cosine)
    else:
        ratio = float(angle) * _D(_S[7] | (_S[8] << 32))
        quadrant = round(ratio)
        reduced = ratio - float(quadrant)
    square = reduced * reduced
    p = [math.fma(square, square + _P[lane], _P[6 + lane]) for lane in (0, 1)]
    q = [math.fma(square, square + _P[2 + lane], _P[8 + lane]) for lane in (0, 1)]
    amplitudes = [reduced * _P[4], _P[5]]
    sine, cosine = [np.float32((amplitudes[lane] * p[lane]) * q[lane]) for lane in (0, 1)]
    if quadrant & 2:
        sine, cosine = -sine, -cosine
    if quadrant & 1:
        sine, cosine = cosine, -sine
    return float(sine), float(cosine)


def _div64(a, b):
    from lg_host import _arm_nan64
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    if (a == 0.0 and b == 0.0) or (math.isinf(a) and math.isinf(b)):
        return math.nan
    with np.errstate(all="ignore"):
        return float(np.float64(a) / np.float64(b))


def _scalar_cosine(x):
    square = x * x
    p = math.fma(square, _C[2], _C[3])
    q = math.fma(square, _C[4], _C[5])
    return math.fma(square, math.fma(square * square, p, q), 1.0)


def _scalar_sine(x):
    square = x * x
    cube = x * square
    p = math.fma(square, _C[6], _C[7])
    fifth = square * cube
    q = math.fma(cube, _C[8], x)
    return math.fma(fifth, p, q)


def _scalar_large(angle, magnitude, cosine):
    index = (magnitude >> 24) - 0x40
    high = angle * _R[index * 2]
    if cosine:
        high += 0.5
    low = angle * _R[index * 2 + 1]
    integer = round(high)
    residual = (high - float(integer)) + low
    signed = -residual if integer & 1 else residual
    square = residual * residual
    p = math.fma(square, square + _C[9], _C[11])
    q = math.fma(square, square + _C[10], _C[12])
    return (signed * p) * (_C[13] * q)


def sinf(angle):
    """Separate Apple sinf0x1902b6118; its polynomial is not sincosf's polynomial."""
    from lg_host import fma32, _arm_mul32
    angle = np.float32(angle)
    magnitude = int(angle.view(np.uint32)) & 0x7fffffff
    if magnitude >= _S[0]:
        return float(_sub32(angle, angle))
    if magnitude >= _S[1]:
        return float(np.float32(_scalar_large(float(angle), magnitude, False)))
    if magnitude < _S[4]:
        return float(_arm_mul32(fma32(angle, _F(_S[6]), angle), _F(_S[5])))
    if magnitude < _S[3]:
        return float(np.float32(_scalar_sine(float(angle))))
    integer = round(float(angle) * _D(_S[7] | (_S[8] << 32)))
    residual = math.fma(-float(integer), _C[0], float(angle))
    result = _scalar_cosine(residual) if integer & 1 else _scalar_sine(residual)
    return float(np.float32(-result if integer & 2 else result))


def cosf(angle):
    """Separate Apple cosf0x1902b6008, including its two-part moderate reduction."""
    from lg_host import _arm_mul32
    angle = abs(np.float32(angle))
    magnitude = int(angle.view(np.uint32))
    if magnitude >= _S[0]:
        return float(_sub32(angle, angle))
    if magnitude >= _S[2]:
        return float(np.float32(_scalar_large(float(angle), magnitude, True)))
    if magnitude < _S[4]:
        return float(_arm_mul32(_sub32(_F(_S[6]), angle), _F(_S[5])))
    if magnitude < _S[3]:
        return float(np.float32(_scalar_cosine(float(angle))))
    integer = round(float(angle) * _D(_S[7] | (_S[8] << 32)))
    residual = math.fma(-float(integer), _C[0], float(angle))
    if magnitude >= _S[1]:
        residual = math.fma(-float(integer), _C[1], residual)
    quadrant = integer + 1
    result = _scalar_cosine(residual) if quadrant & 1 else _scalar_sine(residual)
    return float(np.float32(-result if quadrant & 2 else result))


def global_light_arguments(light_cos_sin, matrix):
    """prepare_layer0x18a7a3fbc..409c: exact atan2f(y,x) arguments.

    The matrix is first narrowed to float32, widened for the inverse, then
    narrowed again. A zero determinant uses the original forward matrix.
    The apparently zero translation terms retain the source's NaN/zero signs.
    """
    from lg_host import _fma64, _arm_mul64, _arm_mul32
    a, b, c, d = [float(np.float32(value)) for value in matrix]
    light_c, light_s = map(np.float32, light_cos_sin)
    cross = _arm_mul64(c, b)
    determinant = _fma64(a, d, -cross)
    if determinant == 0.0:
        xx, xy, yx, yy = map(np.float32, (a, c, b, d))
        tx = ty = np.float32(0.0)
    else:
        inverse = _div64(1.0, determinant)
        av, dv = _arm_mul64(a, inverse), _arm_mul64(d, inverse)
        bv, cv = _arm_mul64(b, inverse), _arm_mul64(c, inverse)
        xx, xy, yx, yy = np.float32(dv), -np.float32(cv), -np.float32(bv), np.float32(av)
        ty = np.float32(_arm_mul64(_fma64(b, inverse, -av), 0.0))
        tx = np.float32(_arm_mul64(_fma64(c, inverse, -dv), 0.0))
    x = _add32(tx, _add32(_arm_mul32(xx, light_c), _arm_mul32(xy, light_s)))
    y = _add32(ty, _add32(_arm_mul32(yx, light_c), _arm_mul32(yy, light_s)))
    return float(y), float(x)


def global_light_layer_angle(light_cos_sin=(0.0, 1.0), matrix=(1.0, 0.0, 0.0, 1.0)):
    return atan2f(*global_light_arguments(light_cos_sin, matrix))
