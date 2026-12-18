"""DesignLibrary Parameters animation vector and weighted composite operations.

0x240931924 encodes Parameters, 0x240930d54 scales its animation vector,
0x24093a060 adds vectors, and 0x2409323f4 decodes into Parameters. The vector
contains different precisions and color spaces from the direct recipe blend.
All addresses refer to the preserved macOS 26.6.1 arm64e DesignLibrary image.
"""

import copy
import struct

from . import color_animation
from .pstruct import F
from .paramcodec import SCHEMAS
from .blend import is_zero

_FLOAT_PATHS = frozenset(("refraction.outerDistances", "highlights.inset", "sdrAdjustment.faceDimming.distances",
                          "contrastEdge.width", "innerGlow.radius"))
_ANGLE_PATHS = frozenset(("highlights.key.spread", "highlights.key.offset", "highlights.fill.spread", "highlights.fill.offset"))


def _kind(path, kind):
    if path in _FLOAT_PATHS:
        return "f"
    return "f" if kind in ("f", "B", "color") else "d"


def _convert(value, schema, path, *, decode, legacy):
    result = {}
    for name, (_, kind) in schema.items():
        v = value[name]
        field = f"{path}.{name}"
        if isinstance(kind, dict):
            out = _convert(v, kind, field, decode=decode, legacy=legacy)
        elif kind == "color":
            if decode:
                out = color_animation.decode(v, legacy=legacy)
                if out[3] == 0.0:                         # 0x24093396c..99c, each optional fill
                    out = None
            else:
                out = color_animation.encode(v if v is not None else (0.0,) * 4, legacy=legacy)
        elif kind == "raw48":
            if decode:
                values = list(v)
                values[6] *= 1.0 / 128.0
                out = struct.pack("<6fd4f", *values).hex()
            else:
                values = list(struct.unpack("<6fd4f", bytes.fromhex(v)))
                values[6] *= 128.0                        # Angle.animatableData
                out = tuple(values)
        elif kind == "B":
            out = int(v > 0.5) if decode else float(v != 0)
        elif len(kind) > 1:
            out = tuple(F(x) for x in v) if field in _FLOAT_PATHS else tuple(v)
        elif field in _ANGLE_PATHS:
            out = v * (1.0 / 128.0 if decode else 128.0)
        else:
            out = F(v) if _kind(field, kind) == "f" else float(v)
        result[name] = out
    return result


def encode(parameters, *, legacy=False):
    out = {"backdropScale": F(parameters["backdropScale"]), "contentOpacity": F(parameters["contentOpacity"])}
    for name, schema in SCHEMAS.items():
        value = parameters[name]
        out[name] = None if value is None else _convert(value, schema, name, decode=False, legacy=legacy)
    return out


def zero():
    return {"backdropScale": 0.0, "contentOpacity": 0.0, **{name: None for name in SCHEMAS}}


def _operate(a, b, schema, path, *, scale):
    out = {}
    for name, (_, kind) in schema.items():
        av = a[name]
        bv = b if scale else b[name]
        field = f"{path}.{name}"
        if isinstance(kind, dict):
            value = _operate(av, bv, kind, field, scale=scale)
        elif kind in ("color", "raw48") or len(kind) > 1:
            pairs = ((x, b) for x in av) if scale else zip(av, bv, strict=True)
            value = []
            for i, (x, y) in enumerate(pairs):
                fp = "f" if kind == "color" or (kind == "raw48" and i != 6) else _kind(field, kind[-1])
                if kind == "raw48" and i == 6:
                    fp = "d"
                if fp == "f":
                    value.append(F(F(x) * F(y)) if scale else F(F(x) + F(y)))
                else:
                    value.append(x * y if scale else x + y)
            value = tuple(value)
        elif _kind(field, kind) == "f":
            value = F(F(av) * F(bv)) if scale else F(F(av) + F(bv))
        else:
            value = av * bv if scale else av + bv
        out[name] = value
    return out


def scaled(vector, weight):
    out = {"backdropScale": F(vector["backdropScale"] * F(weight)),
           "contentOpacity": F(vector["contentOpacity"] * F(weight))}
    for name, schema in SCHEMAS.items():
        value = vector[name]
        out[name] = None if value is None else _operate(value, weight, schema, name, scale=True)
    return out


def add(a, b):
    out = {"backdropScale": F(a["backdropScale"] + b["backdropScale"]),
           "contentOpacity": F(a["contentOpacity"] + b["contentOpacity"])}
    for name, schema in SCHEMAS.items():
        av, bv = a[name], b[name]
        if av is None:
            value = copy.deepcopy(bv)
        elif bv is None:
            value = copy.deepcopy(av)
        else:
            value = _operate(av, bv, schema, name, scale=False)
        out[name] = value
    return out


def decode(vector, *, legacy=False, update_rate=0.0):
    out = {"backdropScale": vector["backdropScale"], "contentOpacity": vector["contentOpacity"], "updateRate": update_rate}
    for name, schema in SCHEMAS.items():
        value = vector[name]
        if value is not None:
            value = _convert(value, schema, name, decode=True, legacy=legacy)
            nil = (all(x == 0 for x in value["distances"]) if name == "tinting" else is_zero(value, schema))
            if nil:
                value = None
        out[name] = value
    return out


# Animation-vector storage. The constructors' explicit load/store layout is
# preserved here for stage-oracle checks, independently of the public dictionary.
_YCC = {"black": (0, "f"), "white": (4, "f"), "saturation": (8, "f"),
        "normalFill": (16, "4f"), "dodgeFill": (32, "4f"), "burnFill": (48, "4f")}
_SPEC = {"height": (0, "d"), "curvature": (8, "d"), "amount": (16, "d"),
         "spread": (32, "d"), "offset": (40, "d"), "ycc": (48, _YCC), "opacity": (112, "f")}
_SHADOW = {"offset": (0, "2d"), "amount": (16, "d"), "height": (24, "d"), "inset": (32, "d"),
           "blurRadius": (40, "d"), "shadowRadius": (48, "d"), "vibrancyContribution": (56, "d"),
           "ycc": (64, _YCC), "opacity": (128, "f")}
_LAYOUT = {
    "shadow": (0x10, 0x84, _SHADOW), "blur": (0xa0, 0x48, SCHEMAS["blur"]),
    "refraction": (0xf0, 0x30, {**SCHEMAS["refraction"], "outerDistances": (32, "2f"), "outerOpacity": (40, "f")}),
    "faceEffects": (0x130, 0x50, {"opacity": (0, "f"), "ycc": (16, _YCC)}),
    "edgeBleed": (0x190, 0x70, {"amount": (0, "d"), "height": (8, "d"), "blurRadius": (16, "d"),
                  "opacity": (32, "f"), "distances": (36, "2f"), "useDarkenBlending": (44, "f"), "ycc": (48, _YCC)}),
    "tinting": (0x210, 0x10, SCHEMAS["tinting"]),
    "highlights": (0x230, 0x104, {"hdr": (0, "f"), "inset": (4, "f"), "key": (16, _SPEC), "fill": (144, _SPEC)}),
    "sdrAdjustment": (0x340, 0x20, {"headroomTransitionPoint": (0, "f"), "shadowOpacityShift": (4, "f"),
                    "faceDimming": (16, {"distances": (0, "2f"), "whitePointShift": (8, "f")})}),
    "lensing": (0x370, 0x40, {"raw": (0, "lensing")}),
    "controlContentLensing": (0x3c0, 0x20, SCHEMAS["controlContentLensing"]),
    "controlDisplacement": (0x3f0, 0x20, SCHEMAS["controlDisplacement"]),
    "contrastEdge": (0x420, 0x10, {**SCHEMAS["contrastEdge"], "width": (8, "f")}),
    "innerGlow": (0x440, 0x10, {**SCHEMAS["innerGlow"], "radius": (8, "f")}),
    "radiosity": (0x460, 0x20, SCHEMAS["radiosity"]),
}


def unpack(data):
    def read(schema, base):
        out = {}
        for name, (offset, kind) in schema.items():
            address = base + offset
            if isinstance(kind, dict):
                value = read(kind, address)
            elif kind == "lensing":
                value = (struct.unpack_from("<3f", data, address) + struct.unpack_from("<3f", data, address + 16)
                         + struct.unpack_from("<d", data, address + 32) + struct.unpack_from("<4f", data, address + 48))
            else:
                values = struct.unpack_from("<" + kind, data, address)
                value = values[0] if len(values) == 1 else values
            out[name] = value
        return out
    result = dict(zip(("backdropScale", "contentOpacity"), struct.unpack_from("<2f", data), strict=True))
    for name, (offset, tag, schema) in _LAYOUT.items():
        result[name] = None if data[offset + tag] == 1 else read(schema, offset)
    return result


def pack(vector):
    data = bytearray(0x481)
    struct.pack_into("<2f", data, 0, vector["backdropScale"], vector["contentOpacity"])
    def write(schema, value, base):
        for name, (offset, kind) in schema.items():
            address = base + offset
            field = value[name]
            if isinstance(kind, dict):
                write(kind, field, address)
            elif kind == "lensing":
                struct.pack_into("<3f", data, address, *field[:3])
                struct.pack_into("<3f", data, address + 16, *field[3:6])
                struct.pack_into("<d", data, address + 32, field[6])
                struct.pack_into("<4f", data, address + 48, *field[7:])
            else:
                struct.pack_into("<" + kind, data, address, *(field if len(kind) > 1 else (field,)))
    for name, (offset, tag, schema) in _LAYOUT.items():
        value = vector[name]
        if value is None:
            data[offset + tag] = 1
        else:
            write(schema, value, offset)
    return bytes(data)
