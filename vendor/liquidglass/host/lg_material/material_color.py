"""Complete DesignLibrary tint-recipe matrix dispatch, sub_24092d91c.

Recipe tags 0x23..0x26 are default, chiclet, adaptiveColor, controlCenter;
other tags are text subvariants with an optional frost payload. Arithmetic and
branch order follow the preserved arm64e listing, not fitted matrices.
"""

import struct

from .pstruct import F


def _f(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


def matrix(rgba, color_scheme, flags, tag=0x23, *, frost=None, opacity=1.0, default_frost=None):
    from . import lg_tintmatrix as T
    from .blend import color as interpolate_color
    rgba = tuple(map(F, rgba))
    r, g, b, alpha = rgba
    dark = color_scheme == 1
    product_alpha = F(alpha * F(opacity))
    if tag == 0x23:
        return T.tint_matrix(rgba, dark, bool(flags & 1), opacity)
    hue, saturation, light = T.rgb_to_hsl(rgba[:3])
    if tag == 0x25:
        if saturation == 0.0:
            inverse = F(1.0 - light)
            lo = F(F(light * _f(0x3f733333)) + F(inverse * 0.0))
            hi = F(light + F(inverse * _f(0x3dcccccd)))
            result = T.ycc_adjust(1, lo, hi, 1.0)
        else:                                              # 0x24092dd9c..de34
            shift = 0.0 if dark else 0.5
            result = [0.0] * 20
            for i, channel in enumerate((r, g, b)):
                result[6 * i] = 0.5
                result[5 * i + 4] = F(T.srgb_encode(channel) - shift)
            result[18] = 1.0
        result[18] = F(product_alpha * result[18])
        return result
    if tag == 0x26:                                        # 0x24092df1c..dfa0
        lo = F(F(light * _f(0x3f333333)) + _f(0x3e19999a))
        hi = F(light + _f(0x3e19999a))
        c1 = T.hsl_to_linear(hue, saturation, hi) + [1.0]
        c0 = T.hsl_to_linear(hue, saturation, lo) + [1.0]
        result = T.colorize(c1, c0, T.ycc_adjust(0, _f(0x3e19999a), _f(0x3f666666), 0.0))
        result[18] = F(product_alpha * result[18])
        return result
    if tag == 0x24:
        if dark:                                           # 0x24092dcfc..dd88
            c1 = rgba
            c0 = interpolate_color(rgba, (0.0, 0.0, 0.0, 1.0), float.fromhex('0x1.e666666666666p-1'))
            adjustment = T.ycc_adjust(0, 0.0, 1.0, F(1.0 - alpha))
        else:                                              # 0x24092dfa4..dfe4
            c1 = [r, g, b, 1.0]
            c0 = T.hsl_to_linear(hue, saturation, F(light * _f(0x3ef33333))) + [1.0]
            adjustment = T.ycc_adjust(0, 0.5, 1.0, 0.5)
        result = T.colorize(c1, c0, adjustment)
        result[18] = F(product_alpha * result[18])
        return result

    # Text recipe initial remap, 0x24092de38..dea0, followed by frost adjustment.
    c0 = T.hsl_to_linear(hue, F(saturation * _f(0x3f99999a)), F(light * _f(0x3f19999a))) + [1.0]
    subdued = bool(flags & 2)
    adjustment = T.ycc_adjust(int(subdued), _f(0x3f19999a) if subdued else 0.5, 1.0, 1.0 if subdued else 0.5)
    result = T.colorize([r, g, b, 1.0], c0, adjustment)
    frost = default_frost if frost is None else frost
    if frost is None:
        lo, hi = -0.25, 0.25
    else:
        value = F(frost)
        t = min(float(value), 1.0) if value >= 0.0 else 0.0
        u = F(1.0 - t)
        lo = F(F(F(t) * _f(0xbe99999a)) + F(u * _f(0xbdcccccd)))
        hi = F(F(F(t) * _f(0x3e99999a)) + F(u * _f(0x3d4ccccd)))
    offset = F(F(light * hi) + F(F(1.0 - light) * lo)) if saturation == 0.0 else (hi if dark else lo)
    base = list(T.IDENTITY)
    for i in range(3):
        base[5 * i + 4] = offset
    if saturation == 0.0:                                  # 0x24092e23c..290
        return base
    inverse_alpha = F(1.0 - float(alpha))                    # 0x24092e2f0..308
    return [F(F(x * inverse_alpha) + F(y * alpha)) for x, y in zip(base, result, strict=True)]
