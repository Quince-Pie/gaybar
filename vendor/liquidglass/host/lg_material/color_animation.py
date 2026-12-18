"""SwiftUICore Color.Resolved animation arithmetic, macOS 26.6.1.

Sources: Color.Resolved.animatableData getter/setter 0x22dbdba94 / 0x22dbdbb6c;
ResolvedGradient.ColorSpace.convertIn/Out 0x22dbd78c4 / 0x22dbd7ba8 (case 2).
Matrix constants below are literal float bit patterns from __TEXT 0x22e7104c8..500.
The legacyInterpolation compatibility flag is an explicit input; its semantic
version gate is initialized at 0x22dbdd258.
"""

import math
import struct

from .pstruct import F


def _f(bits):
    return struct.unpack("<f", struct.pack("<I", bits))[0]


_IN = tuple(tuple(_f(v) for v in row) for row in (
    (0x3ed30eb1, 0x3f094d17, 0x3d52b909),
    (0x3e58fd3b, 0x3f2e4253, 0x3ddbf2f0),
    (0x3db4d7ec, 0x3e903d74, 0x3f214649),
))
_OUT = tuple(_f(v) for v in (0x3fa25c2d, 0x4053b18c, 0x408274ab, 0x40270644,
                            0x3e6c8362, 0x3eaec16a, 0xbb897f53, 0x3f34133e, 0x3fda931e))


def _mul(a, b):
    return F(F(a) * F(b))


def _add(a, b):
    return F(F(a) + F(b))


def _sub(a, b):
    return F(F(a) - F(b))


def convert_in(rgba):
    """Linear extended-sRGB to premultiplied cube-root LMS (gradient case 2)."""
    from .lg_applepowf import powf
    r, g, b, alpha = map(F, rgba)
    lms = [_add(_add(_mul(r, c[0]), _mul(g, c[1])), _mul(b, c[2])) for c in _IN]
    # 0x22dbd7968..79cc: fabs, powf(1/3f), then copy the original sign bit.
    roots = [math.copysign(powf(abs(x), _f(0x3eaaaaab)), x) for x in lms]
    return (*(_mul(x, alpha) for x in roots), alpha)


def convert_out(value):
    """Premultiplied cube-root LMS to linear extended-sRGB (gradient case 2)."""
    l, m, s, alpha = map(F, value)
    if alpha != 0.0:                                  # 0x22dbd7bcc..7c60
        reciprocal = F(1.0 / alpha)
        l, m, s = _mul(l, reciprocal), _mul(m, reciprocal), _mul(s, reciprocal)
    l, m, s = (_mul(x, _mul(x, x)) for x in (l, m, s))
    c = _OUT
    r = _add(_sub(_mul(l, c[2]), _mul(m, c[1])), _mul(s, c[4]))
    g = _sub(_sub(_mul(m, c[3]), _mul(l, c[0])), _mul(s, c[5]))
    b = _add(_mul(s, c[8]), _sub(_mul(l, c[6]), _mul(m, c[7])))
    return r, g, b, alpha


def encode(rgba, *, legacy=False):
    """Color.Resolved.animatableData; scales all four float components by 128."""
    values = tuple(map(F, rgba)) if legacy else convert_in(rgba)
    return tuple(_mul(x, 128.0) for x in values)


def decode(values, *, legacy=False):
    """Color.Resolved.animatableData setter; divides by 128 then converts out."""
    values = tuple(_mul(x, 1.0 / 128.0) for x in values)
    return values if legacy else convert_out(values)


def hdr_encode(rgba, headroom=math.nan, *, legacy=False):
    """Color.ResolvedHDR getter 0x22df38914: NaN headroom becomes zero."""
    return (*encode(rgba, legacy=legacy), F(headroom) if headroom == headroom else 0.0)


def hdr_decode(values, *, legacy=False):
    """Color.ResolvedHDR setter 0x22df389f4: only positive headroom survives."""
    rgba = decode(values[:4], legacy=legacy)
    headroom = F(values[4])
    return rgba, headroom if headroom > 0.0 else math.nan
