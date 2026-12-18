"""Parameters ABI layout from DesignLibrary metadata and the load/store listings.

The codec is also used by independent Apple-function oracle tests. Padding bytes
are initialized to zero; comparison is over fields, not unspecified padding.
"""

import struct

YCC = {"black": (0, "f"), "white": (4, "f"), "saturation": (8, "f"),
       "normalFill": (12, "color"), "dodgeFill": (32, "color"), "burnFill": (52, "color")}
SPECULAR = {"height": (0, "d"), "opacity": (8, "f"), "spread": (16, "d"),
            "curvature": (24, "d"), "amount": (32, "d"), "ycc": (40, YCC), "offset": (112, "d")}
SCHEMAS = {
    "shadow": {"offset": (0, "2d"), "amount": (16, "d"), "height": (24, "d"), "inset": (32, "d"),
               "blurRadius": (40, "d"), "shadowRadius": (48, "d"), "ycc": (56, YCC),
               "opacity": (128, "f"), "vibrancyContribution": (136, "d")},
    "blur": {"radius": (0, "d"), "distances": (8, "5d"), "opacities": (48, "5f"), "opacity": (68, "f")},
    "refraction": {"innerHeight": (0, "d"), "innerAmount": (8, "d"), "outerHeight": (16, "d"),
                   "outerAmount": (24, "d"), "outerDistances": (32, "2d"), "outerOpacity": (48, "f")},
    "faceEffects": {"opacity": (0, "f"), "ycc": (4, YCC)},
    "edgeBleed": {"amount": (0, "d"), "height": (8, "d"), "blurRadius": (16, "d"), "opacity": (24, "f"),
                  "distances": (28, "2f"), "ycc": (36, YCC), "useDarkenBlending": (105, "B")},
    "tinting": {"opacity": (0, "f"), "distances": (4, "3f")},
    "highlights": {"hdr": (0, "f"), "inset": (8, "d"), "key": (16, SPECULAR), "fill": (136, SPECULAR)},
    "sdrAdjustment": {"headroomTransitionPoint": (0, "f"), "shadowOpacityShift": (4, "f"),
                      "faceDimming": (8, {"whitePointShift": (0, "f"), "distances": (8, "2d")})},
    "lensing": {"raw": (0, "raw48")},
    "controlContentLensing": {"height": (0, "d"), "amount": (8, "d"), "inset": (16, "d")},
    "controlDisplacement": {"height": (0, "d"), "amount": (8, "d"), "inset": (16, "d")},
    "contrastEdge": {"hdr": (0, "f"), "opacity": (4, "f"), "width": (8, "d")},
    "innerGlow": {"hdr": (0, "f"), "opacity": (4, "f"), "radius": (8, "d")},
    "radiosity": {"height": (0, "d"), "amount": (8, "d"), "saturation": (16, "d"), "radius": (24, "d")},
}
OFFSETS = {"shadow": (0x18, 0x90), "blur": (0xb0, 0x48), "refraction": (0x100, 0x34),
           "faceEffects": (0x138, 0x49), "edgeBleed": (0x188, 0x69), "tinting": (0x1f4, 0x10),
           "highlights": (0x208, 0x100), "sdrAdjustment": (0x310, 0x20), "lensing": (0x338, 0x30),
           "controlContentLensing": (0x370, 0x18), "controlDisplacement": (0x390, 0x18),
           "contrastEdge": (0x3b0, 0x10), "innerGlow": (0x3c8, 0x10), "radiosity": (0x3e0, 0x20)}


def zero(schema):
    result = {}
    for name, (_, kind) in schema.items():
        if isinstance(kind, dict):
            result[name] = zero(kind)
        elif kind == "color":
            result[name] = None
        elif kind == "raw48":
            result[name] = bytes(48).hex()
        elif len(kind) > 1:
            result[name] = (0.0,) * int(kind[:-1])
        else:
            result[name] = 0 if kind == "B" else 0.0
    return result


def put(buffer, schema, value, base=0):
    for name, (offset, kind) in schema.items():
        field = value[name]
        offset += base
        if isinstance(kind, dict):
            put(buffer, kind, field, offset)
        elif kind == "color":
            if field is None:
                buffer[offset + 16] = 1
            else:
                struct.pack_into("<4f", buffer, offset, *field)
        elif kind == "raw48":
            buffer[offset:offset + 48] = bytes.fromhex(field)
        else:
            args = field if len(kind) > 1 else (field,)
            struct.pack_into("<" + kind, buffer, offset, *args)


def pack(parameters):
    buffer = bytearray(0x401)
    struct.pack_into("<f", buffer, 0, parameters["backdropScale"])
    struct.pack_into("<d", buffer, 8, parameters["updateRate"])
    struct.pack_into("<f", buffer, 16, parameters["contentOpacity"])
    for name, (offset, tag) in OFFSETS.items():
        value = parameters[name]
        if value is None:
            buffer[offset + tag] = 2 if name == "edgeBleed" else 1
        else:
            put(buffer, SCHEMAS[name], value, offset)
    return bytes(buffer)
