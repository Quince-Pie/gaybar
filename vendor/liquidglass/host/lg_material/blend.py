"""DesignLibrary Parameters.blended: sub_2409406a8, macOS 26.6.1.

This is the direct two-recipe interpolation used by text/frost and mix recipes.
ResolvedComposite uses a different animatable representation (composite.py).
Each scalar operation corresponds to a separate FMUL/FADD in the source; no FMA.
"""

import copy
import struct

from .pstruct import F
from .paramcodec import SCHEMAS, zero


def scalar(a, b, t, kind):
    if kind == "f":
        return F(F(F(a) * F(1.0 - t)) + F(F(b) * F(t)))
    return (1.0 - t) * a + t * b


def color(a, b, t):
    """Optional color branch and sub_240995160: interpolate encoded sRGB.

    An absent endpoint borrows the other endpoint's RGB with alpha zero. Both
    absent endpoints remain nil. The color decision clamps at 0/1 independently
    of the surrounding scalar interpolation, which permits extrapolation.
    """
    from .layers import srgb_decode, srgb_encode
    if t <= 0.0:
        return a
    if t >= 1.0:
        return b
    if a is None and b is None:
        return None
    if a is None:
        a = (*b[:3], 0.0)
    if b is None:
        b = (*a[:3], 0.0)
    rgb = tuple(float(srgb_decode(scalar(float(srgb_encode(x)), float(srgb_encode(y)), t, "f")))
                for x, y in zip(a[:3], b[:3], strict=True))
    # Alpha addition order is b*t + a*(1-t) (0x240995300..308).
    alpha = F(F(F(b[3]) * F(t)) + F(F(a[3]) * F(1.0 - t)))
    return (*rgb, alpha)


def structure(a, b, t, schema):
    result = {}
    for name, (_, kind) in schema.items():
        av, bv = a[name], b[name]
        if isinstance(kind, dict):
            result[name] = structure(av, bv, t, kind)
        elif kind == "color":
            result[name] = color(av, bv, t)
        elif kind == "B":
            result[name] = av if t < 0.5 else bv       # 0x24093e458..464
        elif kind == "raw48":
            # Lensing: six floats, Angle.radians double, four floats.
            fmt = "<6fd4f"
            aa, bb = struct.unpack(fmt, bytes.fromhex(av)), struct.unpack(fmt, bytes.fromhex(bv))
            values = [scalar(x, y, t, "d" if i == 6 else "f") for i, (x, y) in enumerate(zip(aa, bb, strict=True))]
            result[name] = struct.pack(fmt, *values).hex()
        elif len(kind) > 1:
            result[name] = tuple(scalar(x, y, t, kind[-1]) for x, y in zip(av, bv, strict=True))
        else:
            result[name] = scalar(av, bv, t, kind)
    return result


def is_zero(value, schema):
    for name, (_, kind) in schema.items():
        field = value[name]
        if isinstance(kind, dict):
            if not is_zero(field, kind):
                return False
        elif kind == "color":
            if field is not None:
                return False
        elif kind == "raw48":
            if any(x != 0.0 for x in struct.unpack("<6fd4f", bytes.fromhex(field))):
                return False
        elif len(kind) > 1:
            if any(x != 0 for x in field):
                return False
        elif field != 0:
            return False
    return True


def parameters(a, b, t):
    """A.blended(with: B, fraction: t), x20=A, x0=B, d0=t, x8=result.

    backdropScale selects the larger endpoint for 0<t<1 and selects B for
    t>=1. updateRate and contentOpacity retain A (initial 0x401-byte copy).
    All other effects interpolate nil as their zero structure and canonicalize.
    """
    t = float(t)
    result = copy.deepcopy(a)
    if t > 0.0:
        if t >= 1.0:
            result["backdropScale"] = b["backdropScale"]
        else:
            aa, bb = a["backdropScale"], b["backdropScale"]
            result["backdropScale"] = bb if aa <= bb else aa
    for name, schema in SCHEMAS.items():
        aa = a[name] if a[name] is not None else zero(schema)
        bb = b[name] if b[name] is not None else zero(schema)
        value = structure(aa, bb, t, schema)
        if name == "tinting":
            # 0x240941648 writes v2=(d0,d2), aliasing s2 before the
            # 0x24094164c comparison; opacity alone does not keep this effect.
            nil = all(d == 0.0 for d in value["distances"])
        else:
            nil = is_zero(value, schema)
        result[name] = None if nil else value
    return result
