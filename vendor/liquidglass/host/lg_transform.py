"""QuartzCore Transform construction, flags and rectangle application (26.6.1).

The flags encode reflections and quarter-turns as well as cached positive scale.
They are produced by the original setters, not inferred from a renderer sample.
"""

from dataclasses import dataclass
import math
import struct
import sys

import numpy as np
from lg_host import _arm_nan64, _arm_mul64, _fma64

IDENTITY = (1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0)
INFINITE_ORIGIN = struct.unpack('<d', struct.pack('<Q', 0xffdfffffffffffff))[0]


def add(a, b):
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    value = a + b
    return math.nan if math.isnan(value) else value


def sub(a, b):
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    value = a - b
    return math.nan if math.isnan(value) else value


def divide(a, b):
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    if (a == 0 and b == 0) or (math.isinf(a) and math.isinf(b)):
        return math.nan
    with np.errstate(all='ignore'):
        return float(np.float64(a) / np.float64(b))


def square_root(value):
    nan = _arm_nan64(value, value)
    if nan is not None:
        return nan
    return math.nan if value < 0 else math.sqrt(value)


@dataclass(frozen=True, slots=True)
class Transform:
    matrix: tuple[float, ...] = IDENTITY
    scale: float = 1.0
    inverse_scale: float = 1.0
    flags: int = 0

    @classmethod
    def affine(cls, a, b, c, d, tx, ty, *, retained_flags=0):
        """set_affine @18a660ac4 and set_affine_rectilinear @18a660bac."""
        a, b, c, d, tx, ty = map(float, (a, b, c, d, tx, ty))
        flags = retained_flags & 0xe0
        scale = inverse = 1.0
        if b == 0.0 and b == c:
            matrix = list(IDENTITY)
            matrix[12:14] = tx, ty
            if a == 1.0 and a == d:
                return cls(tuple(matrix), scale, inverse, flags)
            matrix[0], matrix[5] = a, d
            magnitude = a if a >= 0 else -a
            if a == magnitude:
                orientation = 0 if d == magnitude else 1 if d == -magnitude else 16
            else:
                orientation = 2 if d == magnitude else 3 if d == -magnitude else 16
            flags |= orientation
            if magnitude != 1.0 and not flags & 16:
                scale, inverse, flags = magnitude, divide(1.0, magnitude), flags | 8
        else:
            matrix = [a, b, 0.0, 0.0, c, d, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, tx, ty, 0.0, 1.0]
            if a == 0.0 and a == d:
                magnitude = b if b >= 0 else -b
                if b != magnitude:
                    orientation = 5 if c == -magnitude else 7 if c == magnitude else 16
                else:
                    orientation = 4 if c == -magnitude else 6 if c == magnitude else 16
                flags |= orientation
                if magnitude != 1.0 and orientation <= 15:
                    scale, inverse, flags = magnitude, divide(1.0, magnitude), flags | 8
            else:
                flags |= 16
        return cls(tuple(matrix), scale, inverse, flags)

    @classmethod
    def from_matrix(cls, matrix, *, recognize_affine=True, retained_flags=0):
        """Transform::set(Mat4,bool) @18a67bd14; false forces the general path."""
        if len(matrix) != 16:
            raise ValueError('a matrix contains sixteen doubles')
        matrix = tuple(map(float, matrix))
        affine = all(matrix[i] == 0.0 for i in (2, 3, 6, 7, 8, 9, 11, 14)) and matrix[10] == matrix[15] == 1.0
        if recognize_affine and affine:
            return cls.affine(*(matrix[i] for i in (0, 1, 4, 5, 12, 13)), retained_flags=retained_flags)
        return cls(matrix, 1.0, 1.0, (retained_flags & 0xe0) | 16)

    def pack(self):
        return struct.pack('<16d2dB7x', *self.matrix, self.scale, self.inverse_scale, self.flags)

    def point2(self, point):
        """Mat4Impl::mat4_apply_to_point2 @18a636d0c, including its near-one branch."""
        x, y = point
        m = self.matrix
        factor = _fma64(m[7], y, _fma64(m[3], x, m[15]))
        if not abs(add(factor, -1.0)) < 1e-6:
            factor = divide(1.0, factor) if factor > 0.0 else math.inf
        return tuple(_arm_mul64(_fma64(m[4 + i], y, _fma64(m[i], x, m[12 + i])), factor) for i in (0, 1))

    def rect(self, rectangle):
        """Rect::apply_transform @18a6619d0 and Mat4Impl::mat4_apply_to_rect @18a636bdc."""
        x, y, w, h = map(float, rectangle)
        maximum = w if w > h else h
        if not maximum < sys.float_info.max:                 # B.PL includes unordered
            return x, y, w, h
        if not self.flags & 16:
            if self.flags & 8:
                x, y, w, h = (_arm_mul64(v, self.scale) for v in (x, y, w, h))
            if self.flags & 4:
                x, y, w, h = -add(h, y), x, h, w
            if self.flags & 2:
                x = -add(w, x)
            if self.flags & 1:
                y = -add(y, h)
            return add(x, self.matrix[12]), add(y, self.matrix[13]), w, h
        points = [self.point2(p) for p in ((x, y), (add(x, w), y), (add(x, w), add(y, h)), (x, add(y, h)))]
        low = lambda a, b: a if b > a else b
        high = lambda a, b: a if a > b else b
        minimum = tuple(low(low(points[0][i], points[1][i]), low(points[2][i], points[3][i])) for i in (0, 1))
        maximum = tuple(high(high(points[0][i], points[1][i]), high(points[2][i], points[3][i])) for i in (0, 1))
        size = tuple(sub(maximum[i], minimum[i]) for i in (0, 1))
        if not math.isfinite(add(*size)):
            return INFINITE_ORIGIN, INFINITE_ORIGIN, sys.float_info.max, sys.float_info.max
        return *minimum, *size

    def pad_scale(self):
        """The scale branch consumed by LayerNode and SDFElementGroupNode DOD."""
        if not self.flags & 16:
            return self.scale, self.scale
        a, b, c, d = (self.matrix[i] for i in (0, 1, 4, 5))
        sx = _fma64(b, b, _arm_mul64(a, a))
        sy = _fma64(d, d, _arm_mul64(c, c))
        return (sx, sy) if sx == sy == 1.0 else (square_root(sx), square_root(sy))
