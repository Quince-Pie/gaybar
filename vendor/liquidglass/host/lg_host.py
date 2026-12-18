"""Host-side (CPU) logic of Apple Liquid Glass, extracted from QuartzCore 1195.17 (macOS 26.6.1, build 25G76).

It maps CoreAnimation inputs (layer geometry, CAFilter / CASDF*Effect properties) to exactly what QuartzCore
hands the GPU: render-target sizes, vertex grids, compute dispatches and uniform bytes. The Slang shaders in
../ consume these. Every function re-implements disassembled QuartzCore code, and the docstrings cite the
unslid shared-cache addresses. The float32 / float64 / half rounding steps follow the machine code.
Validation against Metal captures of CoreAnimation is in validate_host.py and README.md ("Evidence").

Units: "layer units" are CoreAnimation points in the space of the layer being drawn; "target px" are pixels
of the render target. The replicas in this repository render at scale 1, so the two coincide there.
"""
import math
import struct
from fractions import Fraction
from functools import lru_cache

import numpy as np
import lg_applepowf
import lg_trig

f32 = np.float32
f16 = np.float16
FLT_MAX = 3.4028234663852886e38


# =============================================================================================
# 0. Numerics
# =============================================================================================

def half(x):
    """ARM FCVT h,s: nearest-even finite conversion; NaNs retain sign/payload and quiet."""
    value = f32(x)
    bits = int(value.view(np.uint32))
    if (bits & 0x7fffffff) > 0x7f800000:
        narrowed = ((bits >> 16) & 0x8000) | 0x7c00 | ((bits & 0x7fffff) >> 13) | 0x0200
        return np.uint16(narrowed).view(np.float16)
    return f16(value)


def ddiv(a, b):
    """IEEE double division (x/0 = inf, 0/0 = nan), as the machine code does it."""
    with np.errstate(divide='ignore', invalid='ignore'):
        return float(np.float64(a) / np.float64(b))


def _frac_to_f32(q):
    if q == 0:
        return f32(0.0)
    s = -1 if q < 0 else 1
    q = abs(q)
    e = math.floor(math.log2(q.numerator) - math.log2(q.denominator))
    while Fraction(2) ** e > q:
        e -= 1
    while Fraction(2) ** (e + 1) <= q:
        e += 1
    e = max(e, -126)
    ulp = Fraction(2) ** (e - 23)
    m = q / ulp
    fl = math.floor(m)
    r = m - fl
    if r > Fraction(1, 2) or (r == Fraction(1, 2) and fl % 2 == 1):
        fl += 1
    return f32(s * float(fl * ulp))


def fmsub32(a, b, c):
    """AArch64 FMSUB (single precision): c - a*b with one rounding."""
    return _frac_to_f32(Fraction(float(c)) - Fraction(float(a)) * Fraction(float(b)))


def powf(x, y):
    """Apple libsystem_m powf, including special input branches (see lg_applepowf)."""
    return f32(lg_applepowf.powf(float(x), float(y)))


def premultiply(color):
    """CGColor filter inputs and effect colours are stored premultiplied: CA::Render::copy_render_value @0x18a7ba384
    and CA::Render::convert_cgcolor_to_float @0x18a620338, which narrows the double components to float first
    (fcvtn 0x18a620434..440) and multiplies in float (fmul 0x18a62048c / 0x18a620494). Returns float32 values
    (r*a, g*a, b*a, a). The colour is assumed to be in the CAContext colorspace already (see
    colormatched_layer_color in README section 5 for the conversions around it)."""
    r, g, b, a = [f32(x) for x in color]
    return (float(r * a), float(g * a), float(b * a), float(a))


def layer_opacity_byte(value):
    """CALayer _copyRenderLayer @0x18a61c1f0..21c and Render::Layer::set_property_value @0x18a678edc..f28.

    Opacity becomes float32, is clamped, then FMADD(value,255,.5) and FCVTZS produce the stored byte.
    NaN reaches FCVTZS and becomes zero. The animated setter clamps the double first; that produces
    the same byte as this float32 path, including values rounded onto zero/one.
    """
    with np.errstate(all='ignore'):
        x = f32(value)
    if math.isnan(x):
        return 0
    x = f32(1.0) if x > 1 else f32(0.0) if x < 0 else x
    return int(fma32(x, f32(255), f32(0.5))) & 0xff


def layer_opacity_float(encoded):
    """Render::Layer::get_property_value @0x18a67a548: byte * float32(1/255), widened by the caller."""
    if not 0 <= encoded <= 255:
        raise ValueError('encoded opacity must be an unsigned byte')
    return f32(encoded) * f32(0.003921569)


def layer_opacity_half(value):
    """Quantized layer opacity narrowed for a premultiplied Metal vertex color."""
    return half(layer_opacity_float(layer_opacity_byte(value)))


# =============================================================================================
# 1. SDF layers (CASDFLayer + CASDFElementLayer) -> SdfFragmentUniforms {float4 arg, tr, arg2}
# =============================================================================================

CONTINUOUS_EXTENT = 1.528665                    # double @0x18a983f10 (+[CALayer cornerCurveExpansionFactor:])
K1, K2 = -1.4457785175867517, 2.8915570351735034  # 0xbff721e8a7a4b61b, 0x400721e8a7a4b61b
MIN_RADIUS = 0.009999999776482582               # 0.01f (@0x18a983430)
SDF_GAUSSIAN_EXPANSION = 2.8                     # debug float CA_SDF_GAUSSIAN_EXPANSION @0x1ecfe085c

# CASDFLayer effect types (Render::SDFLayer +0x88)
FX_VISUALIZATION, FX_OUTPUT, FX_FILL, FX_GRADIENT, FX_CONTOUR, FX_SHADOW, FX_GLASS_HIGHLIGHT, FX_DISPLACEMENT, FX_KEY_FILL = range(9)


def sdf_padding(effect_type, effect=None, smoothness=0.0, gaussian_radius=0.0, effect_offset=0.0):
    """CA::Render::SDFLayer::sdf_padding @0x18a877bcc, including float32 operations.

    Returns (outer padding, inner distance). Inputs are the native effect fields;
    gradient colors/locations share the native count (locations may be absent).
    NaN selection follows the original FCMP conditions. Gaussian expansion is the
    source debug float; shadow expansion separately uses the fixed float2.8.
    """
    e = effect or {}
    # Multiplication by +/-1 is exact. These forms preserve FADD/FSUB operand
    # NaN priority through fma32's accumulator-first ARM propagation, and avoid
    # x86's negative invalid-operation NaN. They are not arithmetic contractions.
    add = lambda a, b: fma32(f32(1.0), f32(b), f32(a))
    sub = lambda a, b: fma32(f32(-1.0), f32(b), f32(a))
    outer, inner = f32(1.0), f32(math.inf)
    if effect_type == FX_VISUALIZATION:
        outer, inner = f32(200.0), f32(200.0)
    elif effect_type == FX_OUTPUT:
        outer, inner = f32(e['maximum']), -f32(e['minimum'])
    elif effect_type == FX_GRADIENT:
        locs, cols = e.get('locations'), e.get('colors', [])
        if locs is not None and len(cols) >= 2:
            last = f32(locs[len(cols) - 1])
            outer = f32(1.0) if last < f32(1.0) else last       # FCSEL MI, 0x18a877c54
            if f32(cols[0][3]) == f32(0.0):
                first = f32(locs[0])
                inner = f32(1.0) if first > f32(-1.0) else -first  # B.LE includes unordered
    elif effect_type == FX_SHADOW:
        outer = _arm_mul32(e['radius'], f32(2.8))
        if e.get('punchout'):
            x, y = abs(f32(e['offset'][0])), abs(f32(e['offset'][1]))
            distance = y if x < y else x                    # FCSEL MI, 0x18a877cec
            outer = add(distance, outer)
    elif effect_type == FX_GLASS_HIGHLIGHT:
        inner = f32(e['height'])
    elif effect_type == FX_DISPLACEMENT:
        outer = -f32(e['maskOffset'])
    elif effect_type == FX_KEY_FILL:
        if e.get('global'):
            key = add(e['keyHeightScale'], e['keyHeightOffset'])
            fill = add(e['fillHeightScale'], e['fillHeightOffset'])
        else:
            key, fill = f32(e['keyHeight']), f32(e['fillHeight'])
        inner = key if key > fill else fill                 # FCSEL GT, 0x18a877d24
    base = fma32(f32(gaussian_radius), f32(SDF_GAUSSIAN_EXPANSION), f32(smoothness))
    outer, inner = add(base, outer), add(base, inner)
    offset = f32(effect_offset)
    grown_inner, inset_outer = add(inner, offset), sub(outer, offset)
    return (float(outer), float(grown_inner)) if offset > f32(0.0) else (float(inset_outer), float(inner))


def sdf_element_blend(subtraction, first, overlaps_earlier):
    """LayerNode::apply @0x18a68c098 (0x18a68c1f0..): blend function of an element drawn into the SDF texture.
    first / overlaps_earlier are the flags that LayerNode::prepare_sublayers_sdf_blending @0x18a854f74 sets.
    blend_arg[0] = float4(max(smoothness, 1e-4)) for 0x39/0x3a."""
    if subtraction:
        return 0x3A          # sdf_subtraction
    if first:
        return 1             # copy (fixed-function)
    if overlaps_earlier:
        return 0x39          # sdf_union
    return 3                 # source-over (fixed-function)


def fma32(a, b, c):
    """AArch64 FMADD (single precision): a*b + c with one rounding."""
    a, b, c = f32(a), f32(b), f32(c)
    if not all(math.isfinite(x) for x in (a, b, c)):
        cbits = int(c.view(np.uint32))
        if ((a == 0 and math.isinf(b)) or (b == 0 and math.isinf(a))) and (cbits & 0x7fffffff) >= 0x7fc00000:
            return f32(math.nan)                            # FPMulAdd: invalid product supersedes a quiet addend NaN
        nan = _arm_nan32(c, a, b)                           # FPMulAdd checks addend before multiplicands
        if nan is not None:
            return nan
        try:
            return f32(math.fma(float(a), float(b), float(c)))
        except ValueError:
            return f32(math.nan)
    exact = Fraction(float(a)) * Fraction(float(b)) + Fraction(float(c))
    if exact == 0 and c == 0 and (a == 0 or b == 0):
        if math.copysign(1.0, float(a) * float(b)) < 0 and math.copysign(1.0, c) < 0:
            return f32(-0.0)
    return _frac_to_f32(exact)


def _arm_nan32(*values):
    """AArch64 default-mode NaN propagation: first signaling NaN, then first quiet NaN."""
    bits = [int(f32(x).view(np.uint32)) for x in values]
    nans = [u for u in bits if (u & 0x7fffffff) > 0x7f800000]
    if not nans:
        return None
    chosen = next((u for u in nans if not u & 0x00400000), nans[0]) | 0x00400000
    return np.uint32(chosen).view(np.float32)


def _arm_mul32(a, b):
    a, b = f32(a), f32(b)
    nan = _arm_nan32(a, b)
    if nan is not None:
        return nan
    if (a == 0 and math.isinf(b)) or (b == 0 and math.isinf(a)):
        return f32(math.nan)                                # ARM default NaN is positive, unlike x86 invalid mul
    return a * b


def _arm_div32(a, b):
    a, b = f32(a), f32(b)
    nan = _arm_nan32(a, b)
    if nan is not None:
        return nan
    if (a == 0 and b == 0) or (math.isinf(a) and math.isinf(b)):
        return f32(math.nan)
    with np.errstate(all='ignore'):
        return a / b


def _arm_nan64(*values):
    bits = [struct.unpack('<Q', struct.pack('<d', float(x)))[0] for x in values]
    nans = [u for u in bits if (u & 0x7fffffffffffffff) > 0x7ff0000000000000]
    if not nans:
        return None
    chosen = next((u for u in nans if not u & 0x0008000000000000), nans[0]) | 0x0008000000000000
    return struct.unpack('<d', struct.pack('<Q', chosen))[0]


def _arm_mul64(a, b):
    a, b = float(a), float(b)
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    if (a == 0 and math.isinf(b)) or (b == 0 and math.isinf(a)):
        return math.nan
    return a * b


def sdf_element_uniforms(w, h, M=None, radius=0.0, radii=None, continuous=True, ovalization=0.5, outset=1.0):
    """CA::OGL::emit_sdf_bounds_internal @0x18a85e900, uniform part (bit-exact on all captures).

    w, h: element bounds size; M = (m00, m01, m10, m11): element -> SDF-root 2x2 (CA row-vector convention),
    or None when the element has no matrix relative to the root (translation only): QuartzCore then uses the
    constants s = 1, tr = (1, +0, +0, 1) (0x18a85ea08..a20) instead of the formula;
    radius: CALayer.cornerRadius, or radii: 4 per-corner radii (cornerRadii widths, corners ordered
    (minX,maxY), (maxX,maxY), (maxX,minY), (minX,minY)); continuous: cornerCurve != circular;
    outset = min(a0, SDF root pad), where a0 = 4096 for SDF effect draws (so it is the pad from sdf_padding())
    and 0 for the glass filters. Returns {arg, tr, arg2, image_function}: image function 0x15
    supercircle_sdf<false> (uniform radius, arg.z = 4) or 0x16 supercircle_sdf<true> (per corner, arg.z = 5)."""
    if M is None:
        s, tr = f32(1.0), (f32(1.0), f32(0.0), f32(0.0), f32(1.0))
    else:                                                          # 0x18a85e9a4..a00
        m00, m01, m10, m11 = [f32(x) for x in M]
        det = fma32(-m11, -m00, -(m10 * m01))                      # fmul s16 ; fnmsub s16 = m11*m00 - s16
        L = max(f32(math.sqrt(fma32(m11, m11, m01 * m01))), f32(math.sqrt(fma32(m10, m10, m00 * m00))))   # fmadd, fsqrt, fmaxnm
        inv = f32(1) / f32(L)
        s = f32(inv * det)
        tr = (f32(inv * m11), f32(-(m01 * inv)), f32(-(m10 * inv)), f32(inv * m00))   # fmul / fnmul
    g = float(f32(-f32(outset) / s))                               # R1 = bounds grown by outset/s (0x18a85ea68..)
    W, H = w - 2 * g, h - 2 * g
    S = (f32(W * float(s)), f32(H * float(s)))                    # fcvtn(size * scale)
    P = (f32(S[0] * f32(0.5)), f32(S[1] * f32(0.5)))
    hs = (f32(P[0] - f32(outset)), f32(P[1] - f32(outset)))        # == element half size * s
    if radii is None:
        r = f32(radius)
        rd = float(r) if r >= f32(MIN_RADIUS) else MIN_RADIUS
        R = rd * float(s)
        mode, imgf = 4.0, 0x15
        if not continuous:
            a2 = (f32(1), f32(1))
        else:
            Re = R * CONTINUOUS_EXTENT
            a2 = tuple(f32(min(max(float(f32(q + q)) * K1 / Re + K2, 0.0), 1.0)) for q in hs)
        arg2 = (a2[0], a2[1], f32(R), f32(0))
    else:
        rr = [f32(max(float(x), MIN_RADIUS)) for x in radii]
        if rr[0] == rr[1] == rr[2] == rr[3]:
            return sdf_element_uniforms(w, h, M, float(rr[0]), None, continuous, ovalization, outset)
        rs = [f32(x * s) for x in rr]
        mode, imgf = 5.0, 0x16
        if continuous:
            rs = [-x for x in rs]                                  # negative radius = continuous corner
        arg2 = tuple(rs)
    return dict(arg=(hs[0], hs[1], f32(mode), f32(ovalization)), tr=tr, arg2=arg2, image_function=imgf, scale=s)


# Quad index tables (4 indices per quad; each quad is drawn as 2 triangles (a,b,c, c,d,a)).
NINE_CORNERS_4 = [0, 1, 5, 4, 3, 7, 6, 2, 10, 11, 15, 14, 9, 13, 12, 8]            # nine_part_indices @0x18a990088
NINE_EDGES_CENTRE_4 = [1, 2, 6, 5, 4, 5, 9, 8, 6, 7, 11, 10, 9, 10, 14, 13, 5, 6, 10, 9]   # @0x18a9900a8 (last quad = centre)
CROSS_6 = [14, 15, 21, 20, 8, 9, 15, 14, 20, 21, 27, 26, 13, 14, 20, 19, 15, 16, 22, 21]           # @0x18a9900d8
CORNERS_6 = [7, 8, 14, 13, 9, 10, 16, 15, 21, 22, 28, 27, 19, 20, 26, 25]                        # @0x18a990100
RING_6 = [2, 3, 9, 8, 26, 27, 33, 32, 12, 13, 19, 18, 16, 17, 23, 22, 0, 1, 7, 6, 1, 2, 8, 7, 6, 7, 13, 12, 4, 5, 11, 10,
          3, 4, 10, 9, 10, 11, 17, 16, 28, 29, 35, 34, 27, 28, 34, 33, 22, 23, 29, 28, 24, 25, 31, 30, 25, 26, 32, 31, 18, 19, 25, 24]  # @0x18a990120


def quads_to_triangles(q):
    out = []
    for i in range(0, len(q), 4):
        a, b, c, d = q[i:i + 4]
        out += [a, b, c, c, d, a]
    return out


def sdf_bounds_geometry(w, h, radius, continuous=True, outset=0.0, max_dist=4096.0, shadow_grow=0.0, shadow_offset=(0.0, 0.0),
                        surface=True, s=1.0):
    """Geometry of CA::OGL::emit_sdf_bounds_internal @0x18a85e900 (0x18a85ef38..f42c) for an element with a
    uniform corner radius and no element -> root matrix (s = 1) or a uniform scale s.

    surface=True is the custom-shader path (glass filters): the draws carry arg.z = mode / -mode / mode-4.
    surface=False is the inline uber-shader path (SDF effects): corners use image function 0x15 and the edges
    and centre use rect_sdf (0x14). Glass background: outset = 0, shadow_grow = 2*inputShadowRadius,
    shadow_offset = +inputShadowOffset (GlassBackgroundFilter::render 0x18a78bbdc..c18).
    Glass foreground: outset = min(root pad, 0), shadow_grow = 0, shadow_offset = (0,0)
    (GlassForegroundFilter::render 0x18a78cd84..cda8). NaN root pad is preserved.
    SDF effects: outset = pad, max_dist = the root's max_dist from sdf_padding(), no shadow.
    max_dist culls the centre quad of a nine-part grid without shadow ring when extent >= max_dist
    (0x18a85f3f8..408). The SDF root's (pad, inner) from sdf_padding() is inherited by every layer below it
    (Renderer::alloc_layer 0x18a686aa0..ab4): glass draws use min(inner, 4096) (for a CASDFOutputEffect root:
    min(smoothness + 2.8*gaussianRadius - minimum, 4096)); element-texture draws use the unclamped inner, or 4096
    when the root has flag bit 10, 43 or 44 (bit 44 = more than one non-absorbed element,
    contains_multiple_sdf_elements_helper @0x18a855edc) (work/agents/sdf/p2_extra/section.md A, 15/15 runs).

    Returns dict(xs, ys, sx, sy, draws): grid lines in element units as doubles (the draw transform maps them
    to the target; transform_vertices then rounds to float32), SDF coordinates per line as float32 (vertex
    +0x10 sdf_uv), and draws = [(quad index list, arg.z or image function)]. The float/double steps follow
    0x18a85ef38..f2d4 exactly (lines from R1 +- f32(ex/s); outer lines and SDF sums rounded to float)."""
    s_f = f32(s)
    g = float(f32(-f32(outset) / s_f))
    R1 = (g, g, w - 2 * g, h - 2 * g)                                  # element bounds (origin 0) grown by outset
    S = (f32(R1[2] * float(s_f)), f32(R1[3] * float(s_f)))
    P = (f32(S[0] * f32(0.5)), f32(S[1] * f32(0.5)))
    r = float(f32(radius)) if f32(radius) >= f32(MIN_RADIUS) else MIN_RADIUS
    extent = r * float(s_f) * CONTINUOUS_EXTENT if continuous else r * float(s_f)
    ext = extent + float(f32(outset))                                  # d4
    mode = 4.0
    R2 = (shadow_offset[0] - shadow_grow / s, shadow_offset[1] - shadow_grow / s, w + 2 * shadow_grow / s, h + 2 * shadow_grow / s)
    shadow = max(shadow_grow, shadow_offset[0], shadow_offset[1]) > 0  # 0x18a85eea4..eb0
    R1x1, R1y1 = R1[2] + R1[0], R1[3] + R1[1]
    ox0 = float(f32(R1[0] if R1[0] < R2[0] else R2[0]))              # outer lines, rounded to float
    oy0 = float(f32(R1[1] if R1[1] < R2[1] else R2[1]))
    R2x1, R2y1 = R2[2] + R2[0], R2[3] + R2[1]
    ox1 = float(f32(R2x1 if R2x1 > R1x1 else R1x1))
    oy1 = float(f32(R2y1 if R2y1 > R1y1 else R1y1))
    nP = (-P[0], -P[1])
    osx = lambda o, e, base: f32(_fma64(o - e, float(s_f), float(base)))         # FMADD d; FCVT s, 0x18a85f010..18
    if not ext >= float(P[0] if P[0] > P[1] else P[1]):                 # FCSEL GT; B.GE (NaN takes grid)
        exf = f32(ext) if ext < float(P[0]) else P[0]                  # 0x18a85ef50..68
        eyf = f32(ext) if ext < float(P[1]) else P[1]
        dx, dy = float(f32(exf / s_f)), float(f32(eyf / s_f))
        ix = [R1[0], R1[0] + dx, R1x1 - dx, R1x1]
        iy = [R1[1], R1[1] + dy, R1y1 - dy, R1y1]
        isx = [nP[0], f32(nP[0] + exf), f32(P[0] - exf), P[0]]
        isy = [nP[1], f32(nP[1] + eyf), f32(P[1] - eyf), P[1]]
        if shadow and surface:
            xs, ys = [ox0] + ix + [ox1], [oy0] + iy + [oy1]
            sx = [osx(ox0, R1[0], nP[0])] + isx + [osx(ox1, R1x1, P[0])]
            sy = [osx(oy0, R1[1], nP[1])] + isy + [osx(oy1, R1y1, P[1])]
            draws = [(CORNERS_6, mode), (RING_6, -mode), (CROSS_6, mode - 4)]
        else:
            xs, ys, sx, sy = ix, iy, isx, isy
            core = NINE_EDGES_CENTRE_4[:16] if extent >= max_dist else NINE_EDGES_CENTRE_4
            draws = [(NINE_CORNERS_4, mode if surface else 0x15), (core, mode - 4 if surface else 0x14)]
    else:                                                              # one part
        if surface and shadow:                                         # 0x18a85f128..
            xs, ys = [ox0, R1[0], R1x1, ox1], [oy0, R1[1], R1y1, oy1]
            sx = [osx(ox0, R1[0], nP[0]), nP[0], P[0], osx(ox1, R1x1, P[0])]
            sy = [osx(oy0, R1[1], nP[1]), nP[1], P[1], osx(oy1, R1y1, P[1])]
            ring = [0, 1, 5, 4, 1, 2, 6, 5, 2, 3, 7, 6, 4, 5, 9, 8, 6, 7, 11, 10, 8, 9, 13, 12, 9, 10, 14, 13, 10, 11, 15, 14]
            draws = [([5, 6, 10, 9], mode), (ring, -mode)]            # centre @0x18a9900c8, then the ring
        else:
            xs, ys, sx, sy = [R1[0], R1x1], [R1[1], R1y1], [nP[0], P[0]], [nP[1], P[1]]
            draws = [([0, 1, 3, 2], mode if surface else 0x15)]
    hs = (f32(P[0] - f32(outset)), f32(P[1] - f32(outset)))
    return dict(xs=xs, ys=ys, sx=[f32(v) for v in sx], sy=[f32(v) for v in sy], draws=draws, hs=hs, shadow=shadow)


def sdf_src_uv(pos, sample_scale, surface_origin, surface_size):
    """generate_sdf_vertex_grid @0x18a85f474 (0x18a85f550..574): vertex +0x18 = fma(pos, srcScale, -origin) * (1/size),
    in float32; pos = the float32 target-px vertex position, origin/size = the source surface's integer origin and
    texture size (the backdrop pyramid for the glass filters)."""
    inv = (f32(1.0) / f32(surface_size[0]), f32(1.0) / f32(surface_size[1]))
    return tuple(f32(fma32(pos[i], sample_scale, -f32(surface_origin[i])) * inv[i]) for i in (0, 1))


# =============================================================================================
# 2. Rounded-rect layer fill (the glass "face": a CALayer with cornerRadius, backgroundColor and a
#    vibrantColorMatrix filter)
# =============================================================================================

def round_rect_fill(x, y, w, h, radius, continuous=True, corners=0xF, sx=1.0, sy=1.0):
    """CA::OGL::fill_round_rect @0x18a8a27cc.
    Returns None when QuartzCore falls back to fill_rect (no rounding visible), else a nine-part grid
    (xs, ys, texcoord lines, image_arg0.xy) whose 8 border quads use image function 0x0b (supercircle
    coverage, continuous) and whose centre quad is plain. (sx, sy): the draw transform's axis scales."""
    if min(w, h) <= 0:
        return None
    k = CONTINUOUS_EXTENT if continuous else 1.0
    ex, ey = radius * k, radius * k                                     # d8, d9 (0x18a8a28a0..8c4)
    if corners == 0 or min(sx * ex, sy * ey) < 1.0:
        return None                                                     # -> fill_rect (0x18a8a2a04)
    arg = (0.0, 0.0)
    if continuous:                                                      # 0x18a8a292c..978, then vtable+0x208
        arg = tuple(float(f32(min(max(v * K1 / e + K2, 0.0), 1.0))) for v, e in ((w, ex), (h, ey)))
    t0, t1 = -1.0, 1.0                                                  # texcoord range returned by the image-function setup (captured)
    tm = float(f32(f32(f32(t1) - f32(t0)) * f32(0.5) + f32(t0)))        # fmadd s4 (0x18a8a2a84..8c)
    xs = [x, x + ex, x + w - ex, x + w]
    ys = [y, y + ey, y + h - ey, y + h]
    us = [t0, tm, tm, t1]
    vs = [t0, tm, tm, t1]
    for lines, tc in ((xs, us), (ys, vs)):                              # clamp_nine_part_rect @0x18a8a2bf8
        if lines[1] > lines[2]:
            mid = float(f32((lines[2] + lines[1]) * 0.5))
            t = float(f32((mid - lines[0]) / (lines[1] - lines[0])))
            tc[1] = float(f32(f32(tc[1] - tc[0]) * f32(t) + f32(tc[0])))
            tc[2] = float(f32(f32(tc[2] - tc[3]) * f32(t) + f32(tc[3])))
            lines[1] = lines[2] = mid
    one_part = (w == h and ex == ey and abs(w - 2 * ex) < 1.0 and corners == 0xF)
    return dict(xs=xs, ys=ys, us=us, vs=vs, image_arg0=arg, one_part=one_part,
                flags=((corners << 22) ^ 0x3C00000) | (0x20000 if continuous else 0))


# =============================================================================================
# 3. Backdrop capture and blur pyramid
# =============================================================================================

def glass_shadow_blur_radius(p):
    """CA::Render::get_glass_filter_shadow_blur_radius @0x18a70e7cc (opacity default 1 here)."""
    return 0.5 * p.get('inputShadowBlurRadius', 25.0) if p.get('inputShadowOpacity', 1.0) > 0 else 0.0


def glass_bleed_blur_radius(p):
    """CA::Render::get_glass_filter_bleed_blur_radius @0x18a70e23c (opacity default 1 here)."""
    return 0.5 * p.get('inputBleedBlurRadius', 100.0) if p.get('inputBleedOpacity', 1.0) > 0 else 0.0


def glass_max_range(p):
    """GlassBackgroundFilter::max_range @0x18a78aae4: the capture replicates edges when this is non-zero."""
    return max(abs(p.get('inputBleedAmount', 0.0)), abs(p.get('inputInnerRefractionAmount', 0.0)),
               abs(p.get('inputOuterRefractionAmount', 0.0)), abs(p.get('inputShadowAmount', 0.0)))


def gaussian_expansion_factor(o, debug_2_8=False):
    """CA::OGL::gaussian_expansion_factor @0x18a78adc4 (doubles @0x18a9839f0..a20): how many radii a gaussian
    of opacity o reaches. Both branches are fused (FMADD 0x18a78ae74 / 0x18a78ae34); a non-finite log gives 0
    (0x18a78ae38..e50). debug_2_8: the debug byte 0x1ecfe0b0b, which makes it return 2.8 (@0x18a9835d8)."""
    if debug_2_8:
        return 2.8
    if o >= 0.505:
        return _fma64(o, 0.10101010101010102, 1.598989898989899)
    if o <= 0.005:
        return 0.0
    t = o + -0.005
    t = 0.0 if t < 0 else t
    if t + t == 0 or t != t:
        return 0.0
    ln = math.log(t + t)
    r = _fma64(ln, 0.3, 1.65)
    return (0.0 if r < 0 else r) if math.isfinite(ln) else 0.0


def _rect_empty(r):
    return not (r[2] > 0 and r[3] > 0)


def _rect_finite(r):
    return max(r[2], r[3]) < 1.7976931348623157e308


def _rect_union(a, b):
    """Bounds union (the bounding rectangle); an empty operand is ignored."""
    if _rect_empty(a):
        return b
    if _rect_empty(b):
        return a
    x0, y0 = min(a[0], b[0]), min(a[1], b[1])
    x1, y1 = max(a[0] + a[2], b[0] + b[2]), max(a[1] + a[3], b[1] + b[3])
    return (x0, y0, x1 - x0, y1 - y0)


def _rect_intersect(a, b):
    x0, y0 = max(a[0], b[0]), max(a[1], b[1])
    x1, y1 = min(a[0] + a[2], b[0] + b[2]), min(a[1] + a[3], b[1] + b[3])
    return (x0, y0, x1 - x0, y1 - y0) if x1 > x0 and y1 > y0 else (x0, y0, 0.0, 0.0)


def _glass_extent_inputs(p):
    """The glassBackground inputs DOD / ROI read, with their defaults (0x18a78c6a4..c7b8, 0x18a78c8c4..8d0,
    get_glass_filter_bleed_blur_radius @0x18a70e23c)."""
    off = p.get('inputShadowOffset', (0.0, 10.0))
    return dict(off=(float(off[0]), float(off[1])), shR=float(p.get('inputShadowRadius', 25.0)), shOp=float(p.get('inputShadowOpacity', 1.0)),
                blurR=float(p.get('inputBlurRadius', 30.0)), bleedR=glass_bleed_blur_radius(p),
                contrib=float(p.get('inputShadowVibrancyContribution', 1.0)), outer=float(p.get('inputOuterRefractionAmount', 100.0)))


def glass_dod(R, p, G):
    """GlassBackgroundFilter::DOD @0x18a78c65c in double: the area the glass filter of content rect R can change.
    G: the backdrop bounds (get_backdrop_bounds @0x18a7fb838: bounds outset by marginWidth). Outsets apply only to
    finite, non-empty rects.
      e  = gexp(shadow opacity) * shadow radius; S1 = R outset by e (0x18a78c71c..788)
      k  = max(2 * blur radius, bleed blur radius) (0x18a78c7bc..7c4); Rb = R outset by 2.8k (0x18a78c99c..9e0)
      U  = Rb u (S1 + shadow offset) (0x18a78c800)
      shadow vibrancy contribution == 0: G = G u (G outset by -f32(max(0, e - outer refraction)) + offset)
                                         (0x18a78c8b0..a04)
      DOD = U n G"""
    q = _glass_extent_inputs(p)
    x, y, w, h = R
    live = _rect_finite(R) and min(w, h) > 0
    e = gaussian_expansion_factor(q['shOp']) * q['shR']
    S1 = R
    if live:
        d = -e
        S1 = (x + d, y + d, _fma64(e, 2.0, w), _fma64(e, 2.0, h))
        if min(S1[2], S1[3]) <= 0:
            S1 = (S1[0], S1[1], 0.0, 0.0)
    k = 2 * q['blurR'] if q['bleedR'] < 2 * q['blurR'] else q['bleedR']
    Rb = R
    if live:
        t = k * -2.8
        Rb = (x + t, y + t, _fma64(k, 5.6, w), _fma64(k, 5.6, h))
        if Rb[2] <= 0 or Rb[3] <= 0:
            Rb = (Rb[0], Rb[1], 0.0, 0.0)
    U = _rect_union(Rb, (S1[0] + q['off'][0], S1[1] + q['off'][1], S1[2], S1[3]))
    if q['contrib'] == 0.0:
        d0 = e - q['outer']
        d3 = 0.0 if d0 < 0 else d0
        Gp = G
        if _rect_finite(G) and min(G[2], G[3]) > 0:
            dn = -float(f32(d3))                                       # fcvt s / fneg / fcvt d
            Gp = (G[0] + dn, G[1] + dn, G[2] - (dn + dn), _fma64(dn, -2.0, G[3]))
            if min(Gp[2], Gp[3]) <= 0:
                Gp = (Gp[0], Gp[1], 0.0, 0.0)
        G = _rect_union(G, (Gp[0] + q['off'][0], Gp[1] + q['off'][1], Gp[2], Gp[3]))
    if _rect_empty(U):
        return U
    if _rect_empty(G):
        return (U[0], U[1], 0.0, 0.0)
    return _rect_intersect(U, G)


def aa_round(D, antialias=True):
    """Updater::prepare_layer: round_out (0x18a7a621c..6248), then outset by 1 when the double rect was not
    integral and the layer allows edge antialiasing (0x18a7a62b4..6368)."""
    if _rect_empty(D):
        return (0, 0, 0, 0)
    x0, y0 = math.floor(D[0]), math.floor(D[1])
    I = (x0, y0, math.ceil(D[0] + D[2]) - x0, math.ceil(D[1] + D[3]) - y0)
    if antialias and tuple(I) != tuple(D):
        I = (I[0] - 1, I[1] - 1, I[2] + 2, I[3] + 2)
    return I


def backdrop_group_region(B, margin, element_rects, element_outset, p):
    """BackdropGroup+0x248, the region a full capture redraws: the bounds union (0x18a7a6660..6780) of
    aa_round(glass_dod(R)) over R = the backdrop layer rect B and every SDF element rect in its subtree outset by
    element_outset (= the SDF layer's smoothness + CASDFOutputEffect.maximum)."""
    G = (B[0] - margin, B[1] - margin, B[2] + 2 * margin, B[3] + 2 * margin)
    reg = aa_round(glass_dod(tuple(float(v) for v in B), p, G))
    for (x, y, w, h) in element_rects:
        R = (x - element_outset, y - element_outset, w + 2 * element_outset, h + 2 * element_outset)
        reg = _rect_union(reg, aa_round(glass_dod(R, p, G)))
    return tuple(int(v) for v in reg)


def _round_out(r):
    x0, y0 = math.floor(r[0]), math.floor(r[1])
    return (x0, y0, math.ceil(r[0] + r[2]) - x0, math.ceil(r[1] + r[3]) - y0)


def glass_filter_source_roi(b, p):
    """GlassBackgroundFilter::filter_source_roi @0x18a78ab74 on integer bounds b: b u round_out(b outset by
    shadow radius * gexp(shadow opacity), minus the shadow offset)."""
    q = _glass_extent_inputs(p)
    x, y, w, h = [float(v) for v in b]
    R = (x, y, w, h)
    if _rect_finite(R) and min(w, h) > 0:
        d = -(q['shR'] * gaussian_expansion_factor(q['shOp']))
        R = (x + d, y + d, w - (d + d), _fma64(d, -2.0, h))
        if min(R[2], R[3]) <= 0:
            R = (R[0], R[1], 0.0, 0.0)
    if _rect_empty(R):
        return tuple(b)
    u = _rect_union((x, y, w, h), _round_out((R[0] - q['off'][0], R[1] - q['off'][1], R[2], R[3])))
    return tuple(int(v) for v in u)


def glass_roi(R, p):
    """GlassBackgroundFilter::ROI @0x18a78c218: the source area the glass filter reads for output rect R.
    U = (R outset by 2.8k) u (R outset by e, minus the shadow offset) u (R outset by glass_max_range)
    (0x18a78c2b4..c554, k and e as in glass_dod); with shadow vibrancy contribution 0 it is outset by 1 and
    rounded out (0x18a78c558..c614), otherwise returned fractional."""
    q = _glass_extent_inputs(p)
    x, y, w, h = R
    live = _rect_finite(R) and min(w, h) > 0
    A = R
    if live:
        e = -(q['shR'] * gaussian_expansion_factor(q['shOp']))
        A = (x + e, y + e, w - (e + e), _fma64(e, -2.0, h))
        if min(A[2], A[3]) <= 0:
            A = (A[0], A[1], 0.0, 0.0)
    m = glass_max_range(p)
    Bm = R
    if live:
        Bm = (x - m, y - m, _fma64(m, 2.0, w), _fma64(m, 2.0, h))
        if min(Bm[2], Bm[3]) <= 0:
            Bm = (Bm[0], Bm[1], 0.0, 0.0)
    k = 2 * q['blurR'] if q['bleedR'] < 2 * q['blurR'] else q['bleedR']
    Rp = R
    if live:
        Rp = (x + k * -2.8, y + k * -2.8, _fma64(k, 5.6, w), _fma64(k, 5.6, h))
        if Rp[2] <= 0 or Rp[3] <= 0:
            Rp = (Rp[0], Rp[1], 0.0, 0.0)
    U = _rect_union(_rect_union(Rp, (A[0] - q['off'][0], A[1] - q['off'][1], A[2], A[3])), Bm)
    if q['contrib'] == 0.0:
        if _rect_finite(U) and min(U[2], U[3]) > 0:
            U = (U[0] - 1.0, U[1] - 1.0, U[2] + 2.0, U[3] + 2.0)
            if U[2] <= 0 or U[3] <= 0:
                U = (U[0], U[1], 0.0, 0.0)
        if _rect_finite(U) and min(U[2], U[3]) > 0:
            U = _round_out(U)
    return U


def surface_texture_size(w, h):
    """MetalContext::create_surface_with_properties, general path (0x18a820a88..ae0): sizes rounded up to 64."""
    return (-(-w // 64) * 64, -(-h // 64) * 64)


def sdf_offscreen_plan(region, element_rects, element_outset, C, p):
    """The offscreen a glass filter renders its SDF source into when the SDF is not drawn inline (several
    elements, e.g. NSGlassEffectContainerView): the FilterNode ROI bounds b (FilterNode+0xa0) = the group region
    u round_out(each element rect outset by element_outset); surface S = glass_filter_source_roi(b) (created via
    RenderSurface::set_dest <- ImagingNode::render <- retain_surface <- FilterNode::apply); texture =
    surface_texture_size(S); render-pass extent: node ROI = round_out(glass_roi(C)) (ImagingNode::add_roi
    @0x18a68a53c), extended by max(0, ROI end - S end) in RenderSurface::set_dest (0x18a854954..4970) and
    clamped by MetalContext::extend_surface (0x18a821504..1538) to min(S.size + ext + 1, texture)."""
    b = tuple(region)
    for (x, y, w, h) in element_rects:
        b = _rect_union(b, _round_out((x - element_outset, y - element_outset, w + 2 * element_outset, h + 2 * element_outset)))
    S = glass_filter_source_roi(tuple(int(v) for v in b), p)
    tex = surface_texture_size(S[2], S[3])
    roi = _round_out(glass_roi(tuple(float(v) for v in C), p))
    ext = (max(0, roi[0] + roi[2] - (S[0] + S[2])), max(0, roi[1] + roi[3] - (S[1] + S[3])))
    extent = (min(S[2] + ext[0] + 1, tex[0]), min(S[3] + ext[1] + 1, tex[1]))
    return dict(roi_bounds=b, surface=S, origin=(S[0], S[1]), texture_size=tex, node_roi=roi, extension=ext, pass_extent=extent)


def group_blur_radii(p, rmin=FLT_MAX, rmax=0.0):
    """Updater::prepare_layer 0x18a7a7644..774 (per glassBackground filter of a backdrop group).
    Returns (rmin, rmax): the blur radii the backdrop pyramid must cover. QuartzCore re-reads
    inputBlurOpacity3 (default 0.4) as a radius at 0x18a7a7740."""
    sh = f32(glass_shadow_blur_radius(p))
    bl = f32(glass_bleed_blur_radius(p))
    br = f32(p.get('inputBlurRadius', 30.0))
    rmax = max(rmax, sh, bl, br)
    uniform = not (p.get('inputShadowOpacity', 1.0) > 0 or p.get('inputBleedOpacity', 1.0) > 0 or p.get('inputBlurOpacity0', 1.0) != 1.0 or
                   p.get('inputBlurOpacity2', 0.1) != 1.0 or p.get('inputBlurOpacity3', 0.1) != 1.0 or p.get('inputBlurOpacity4', 0.4) != 1.0)
    if uniform:
        return float(br), float(rmax)
    return float(min(min(rmin, sh, bl), f32(p.get('inputBlurOpacity3', 0.4)))), float(rmax)


def projection_matrix(origin, size):
    """MetalContext::update_projection_matrix @0x18a821f14: the MVP (vertex buffer 2, column-major float4x4)
    for a surface with integer origin and size, in float32 exactly as QuartzCore computes it (surface flags
    0x200 (rotated) and 0x100 (flipped) clear, which is the case for every surface in the captures)."""
    l, r = f32(origin[0]), f32(origin[0] + size[0])
    t, b = f32(origin[1]), f32(origin[1] + size[1])
    ix = f32(1.0) / (r - l)
    iy = f32(1.0) / (b - t)
    return (ix + ix, 0.0, 0.0, 0.0, 0.0, iy * f32(-2.0), 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -((r + l) * ix), (b + t) * iy, 0.0, 1.0)


def _affine_bbox(r, M):
    """Bounding box of rect r mapped by the affine M = (m11, m12, m21, m22, tx, ty), row-vector convention."""
    xs, ys = [], []
    for px, py in ((r[0], r[1]), (r[0] + r[2], r[1]), (r[0], r[1] + r[3]), (r[0] + r[2], r[1] + r[3])):
        xs.append(px * M[0] + py * M[2] + M[4])
        ys.append(px * M[1] + py * M[3] + M[5])
    return (min(xs), min(ys), max(xs) - min(xs), max(ys) - min(ys))


def backdrop_group_region_affine(size, margin, element_rects, element_outset, p, M):
    """backdrop_group_region for a glass layer that reaches the capture space through the affine
    M = (m11, m12, m21, m22, tx, ty) (row vectors, CA convention; M includes the layer position). Each DOD
    (glass_dod of the layer bounds (0, 0, w, h) and of every element rect outset by element_outset, computed in the
    layer's own space with G = the bounds outset by marginWidth) is mapped to the capture space as a bounding box,
    then aa_round, then unioned (cpu-backdrop phase 4, traced on a 0.8 scale, a 10 degree rotation and a 30 degree
    rotation with 0.9 scale; validated through validate_host.validate_inplace_captures)."""
    w, h = size
    B = (0.0, 0.0, float(w), float(h))
    G = (B[0] - margin, B[1] - margin, B[2] + 2 * margin, B[3] + 2 * margin)
    reg = aa_round(_affine_bbox(glass_dod(B, p, G), M))
    for (x, y, ew, eh) in element_rects:
        R = (x - element_outset, y - element_outset, ew + 2 * element_outset, eh + 2 * element_outset)
        reg = _rect_union(reg, aa_round(_affine_bbox(glass_dod(R, p, G), M)))
    return tuple(int(v) for v in reg)


def capture_quads(rects, C, s, clip):
    """capture_backdrop quad loop (0x18a696840..6e5c) for the rects of the region shape (ShapeIterator::iterate
    @0x18a649bc4). Each rect r is clipped to the source bounds `clip` (0x18a696990..69e8); its main quad is
    (floor(s*x0), floor(s*y0), ceil(s*x1), ceil(s*y1)) in float (0x18a69690c..918) with texcoords quad / s
    (target px). When s != 1 (0x18a696ae4..aec) a 1-texel strip lies outside every quad edge that EQUALS the
    matching edge of the capture rect C, plus the corner where two such edges meet; strips sample the adjacent
    texel centre (edge replication). Order: left, top-left, top, top-right, right, bottom-right, bottom,
    bottom-left (0x18a696b68..6e5c). Returns [((x0, y0, x1, y1), (u0, v0, u1, v1))]."""
    out = []
    Cx0, Cy0, Cx1, Cy1 = C[0], C[1], C[0] + C[2], C[1] + C[3]
    sf = f32(s)
    inv = f32(1.0) / sf
    ox, oy = clip[0], clip[1]                   # the source surface's origin (0 for the destination)
    for r in rects:
        r = _rect_intersect(r, clip)
        if _rect_empty(r):
            continue
        x, y, w, h = r
        X0, Y0 = math.floor(sf * f32(x)), math.floor(sf * f32(y))
        X1, Y1 = math.ceil(sf * f32(x + w)), math.ceil(sf * f32(y + h))
        # texcoords relative to the source origin with the sub-pixel term, fused (0x18a696920..934, 0x18a696958..984):
        # u = fma(fmsub(s, x, X), 1/s, x - o.x); equals X/s only for dyadic s with an integral origin (cpu-backdrop p4)
        u0 = float(fma32(fmsub32(sf, f32(x), f32(X0)), inv, f32(x - ox)))
        v0 = float(fma32(fmsub32(sf, f32(y), f32(Y0)), inv, f32(y - oy)))
        u1 = float(fma32(fmsub32(sf, f32(x + w), f32(X1)), inv, f32(x - ox + w)))
        v1 = float(fma32(fmsub32(sf, f32(y + h), f32(Y1)), inv, f32(y - oy + h)))
        out.append(((X0, Y0, X1, Y1), (u0, v0, u1, v1)))
        if s == 1.0:
            continue
        L, T, R, B = Cx0 == x, Cy0 == y, Cx1 == x + w, Cy1 == y + h
        if L:
            out.append(((X0 - 1, Y0, X0, Y1), (u0 + .5, v0, u0 + .5, v1)))
            if T:
                out.append(((X0 - 1, Y0 - 1, X0, Y0), (u0 + .5, v0 + .5, u0 + .5, v0 + .5)))
        if T:
            out.append(((X0, Y0 - 1, X1, Y0), (u0, v0 + .5, u1, v0 + .5)))
            if R:
                out.append(((X1, Y0 - 1, X1 + 1, Y0), (u1 - .5, v0 + .5, u1 - .5, v0 + .5)))
        if R:
            out.append(((X1, Y0, X1 + 1, Y1), (u1 - .5, v0, u1 - .5, v1)))
            if B:
                out.append(((X1, Y1, X1 + 1, Y1 + 1), (u1 - .5, v1 - .5, u1 - .5, v1 - .5)))
        if B:
            out.append(((X0, Y1, X1, Y1 + 1), (u0, v1 - .5, u1, v1 - .5)))
            if L:
                out.append(((X0 - 1, Y1, X0, Y1 + 1), (u0 + .5, v1 - .5, u0 + .5, v1 - .5)))
    return out


def capture_plan(frame, margin, scale, target_size, p, region=None):
    """capture_backdrop @0x18a693f54. frame: backdrop layer rect (target px); margin: marginWidth;
    scale: CABackdropLayer.scale; p: the glassBackground inputs; region: the group region a full capture
    redraws (backdrop_group_region; None = the capture rect C, which is what it is for a backdrop without SDF
    elements whose DOD covers C).
    Returns the capture surface bounds S (target px * scale), its texture and pass sizes, the fragment
    shader, the draw (quads, MVP, texture matrix) and the downsample tap uniforms."""
    s = min(max(scale, 0.01), 1.0)                                     # 0x18a694adc..afc
    A = (frame[0] - margin, frame[1] - margin, frame[2] + 2 * margin, frame[3] + 2 * margin)   # get_backdrop_bounds @0x18a7fb838
    x0, y0 = max(A[0], 0), max(A[1], 0)
    x1, y1 = min(A[0] + A[2], target_size[0]), min(A[1] + A[3], target_size[1])
    C = (x0, y0, x1 - x0, y1 - y0) if x1 > x0 and y1 > y0 else (0, 0, 0, 0)
    replicate = glass_max_range(p) != 0                                # desired_src_edge_replication @0x18a9011a4
    X0, Y0, X1, Y1 = C[0] * s, C[1] * s, (C[0] + C[2]) * s, (C[1] + C[3]) * s
    if replicate:                                                      # interior rounding 0x18a695268..290
        S = (math.ceil(X0), math.ceil(Y0), math.floor(X1) - math.ceil(X0), math.floor(Y1) - math.ceil(Y0))
    else:                                                              # Bounds::set_exterior
        S = (math.floor(X0), math.floor(Y0), math.ceil(X1) - math.floor(X0), math.ceil(Y1) - math.floor(Y0))
    # capture_backdrop 0x18a6951d0..51dc leaves without allocating a surface
    # when the smaller rounded dimension is below one texel.
    if min(S[2:]) < 1:
        return None
    tex = (-(-S[2] // 64) * 64, -(-S[3] // 64) * 64)                   # create_surface_with_properties: round up to 64 (0x18a820a88..ae0)
    extent = (min(S[2] + 17, tex[0]), min(S[3] + 17, tex[1]))          # MetalContext::extend_surface(16,16) @0x18a821504
    quads = capture_quads([region if region is not None else C], C, s, (0, 0, target_size[0], target_size[1]))
    Q = quads[0][0]                                                    # main quad of the first region rect
    if s >= 0.5:
        shader, taps = 'image', None
    elif s >= 0.25:
        t = math.sqrt(min(2 - 4 * s, 1.0))
        shader, taps = 'downsample_4', [(-t, t), (t, t), (-t, -t), (t, -t)]
    else:
        t = 0.5 * math.sqrt(min(2 - 8 * s, 1.0)) + 0.5
        shader, taps = 'downsample_8', [(t, t), (t, 3 * t), (3 * t, t), (3 * t, 3 * t)]
    mvp = projection_matrix((S[0], S[1]), tex)                         # capture space, origin S.xy
    return dict(scale=s, backdrop_rect=A, capture_rect=C, surface_bounds=S, texture_size=tex, pass_extent=extent, quad=Q,
                quads=quads, shader=shader, taps=taps, replicate_edges=replicate, mvp=mvp,
                texture_matrix=(1.0 / target_size[0], 1.0 / target_size[1], 0.0, 0.0))


def downsample_uniforms(capture, source_size):
    """Fragment buffer 1 of downsample_4/8 (DownsampleBlurUniforms {float2 offset[8]; half4 weight[2]}):
    the tap offsets divided by the source texture size, weights 0.25 (table @0x18a993714)."""
    offs = [(x / source_size[0], y / source_size[1]) for x, y in capture['taps']] if capture['taps'] else []
    offs += [(0.0, 0.0)] * (8 - len(offs))
    b = b''.join(struct.pack('<2f', *o) for o in offs)
    return b + np.array([0.25] * 4 + [0.0] * 4, dtype=np.float16).tobytes()


def variable_blur_parameters(w, h, bounds, r0, r1):
    """compute_variable_blur_parameters @0x18a72126c."""
    R1 = f32(r1 * f32(1.6))
    R0 = f32(r0 * f32(1.6))
    L_size = int(math.floor(math.log2(max(w, h))) + 1)
    L_blur = int(max(math.ceil(math.log2(R1)), 0) + 1) if R1 > 0 else 1
    if L_blur == 1 and R1 != 0:
        L_blur = 2
    levels = min(L_blur, L_size)
    align = float(1 << min(levels, 7))
    x, y, rw, rh = [float(v) for v in bounds]
    if min(rw, rh) > 0:
        d = -r1
        x += 2.8 * d; y += 2.8 * d; rw += -5.6 * d; rh += -5.6 * d
    if levels:
        x, y, rw, rh = x / align, y / align, rw / align, rh / align
        X0, Y0, X1, Y1 = math.floor(x), math.floor(y), math.ceil(x + rw), math.ceil(y + rh)
        x, y, rw, rh = X0 * align, Y0 * align, (X1 - X0) * align, (Y1 - Y0) * align
    rnd = lambda v: int(math.trunc(v + math.copysign(0.5, v)))         # fcvtzs(x + copysign(0.5, x))
    b = (rnd(x), rnd(y), rnd(x + rw) - rnd(x), rnd(y + rh) - rnd(y))
    lm = max(math.floor(math.log2(R0)), 0) if R0 > 0 else 0
    return dict(levels=levels, align=align, bounds=b, min_level=min(max(levels - 1, 0), lm), r0x16=R0, r1x16=R1)


def blur_pyramid_plan(capture, radii, transform_scale=1.0):
    """prepare_blur_mipmap @0x18a9029d4 + MetalContext::create_variable_blur_mip_surface @0x18a81f374.
    radii = group_blur_radii(...). Returns the pyramid texture (size, mip count), its origin and sample
    scale (BackdropBuffer+0x1c) and the compute dispatches with their uniforms (lg_blur.slang):
    'copy' = variable_blur_copy_base_mip_compute (lg_metal_blur.slang LG_KERNEL=1, 20x20 threads per 32x32
    tile), 'downsample' = one dispatch per further level of variable_blur_downsample_compute_agx2 (the kernel
    QuartzCore binds on the M1 Max; LG_KERNEL=4, 16x16 threads per 16x32 tile)."""
    rmin, rmax = radii
    if rmax == 0:
        return None
    ss = transform_scale * capture['scale']
    S = capture['surface_bounds']
    vb = variable_blur_parameters(S[2], S[3], S, f32(rmin * ss), f32(rmax * ss))
    no_base = vb['min_level'] != 0
    n_mips = vb['levels'] - 1 if no_base else vb['levels']
    b = vb['bounds']
    bounds = tuple(int(v / 2) for v in b) if no_base else b          # division toward zero
    tex = (-(-bounds[2] // 64) * 64, -(-bounds[3] // 64) * 64)
    halve = lambda v: v // 2 if v > 3 else 1
    if no_base:
        dst0, dst1, dst1_level = (2 * tex[0], 2 * tex[1]), tex, 0
    else:
        dst0, dst1, dst1_level = tex, (halve(tex[0]), halve(tex[1])), 1
    copy = dict(tex_coord_base=(b[0] - S[0], b[1] - S[1]), tex_coord_clamp=(0, 0, S[2] - 1, S[3] - 1), dst_0_size=dst0,
                dst_1_size=dst1, dst_1_level=dst1_level, no_base_mip=int(no_base),
                groups=((dst0[0] + 31) >> 5, (dst0[1] + 31) >> 5), threads=(20, 20))
    downs, size = [], dst1
    for lvl in range(dst1_level + 1, n_mips):
        size = (halve(size[0]), halve(size[1]))
        downs.append(dict(src_level=lvl - 1, dst_level=lvl, dst_w=size[0], dst_h=size[1], dst_dx=1.0 / size[0], dst_dy=1.0 / size[1],
                          groups=((size[0] + 15) >> 4, (size[1] + 31) >> 5), threads=(16, 16)))
    return dict(mip_count=n_mips, origin=bounds[:2], bounds=bounds, texture_size=tex, sample_scale=capture['scale'] * (0.5 if no_base else 1.0),
                copy=copy, downsample=downs, params=vb)


def pack_blur_copy_uniforms(c):
    """BlurCopyBaseMipUniforms (lg_blur.slang), 28 bytes."""
    return struct.pack('<2h2x2x4h2H2HH?x', *c['tex_coord_base'], *c['tex_coord_clamp'], *c['dst_0_size'], *c['dst_1_size'],
                       c['dst_1_level'], bool(c['no_base_mip']))


def pack_blur_downsample_uniforms(d):
    """BlurDownsampleUniforms (lg_blur.slang), 16 bytes."""
    return struct.pack('<4H2f', d['src_level'], d['dst_level'], d['dst_w'], d['dst_h'], d['dst_dx'], d['dst_dy'])


# =============================================================================================
# 4. Colour matrices
# =============================================================================================

YCC_M1 = [f32(x) for x in (0.212599993, 0.715200007, 0.0722000003, 0, 0, -0.114600003, -0.385399997, 0.5, 0, 0.5,
                           0.5, -0.4542, -0.0458000004, 0, 0.5, 0, 0, 0, 1, 0)]        # @0x18a986658 RGB -> YCbCr (BT.709)
YCC_M2 = [f32(x) for x in (1, 0, 1.57480001, 0, -0.787400007, 1, -0.187324002, -0.468124002, 0, 0.32772401,
                           1, 1.8556, 0, 0, -0.9278, 0, 0, 0, 1, 0)]                  # @0x18a9866a8 YCbCr -> RGB


def color_matrix_concat(a, b):
    """CA::concat(out, a, b) @0x18a77f2b4: out = a o b (b applied first), 4x5 row-major float matrices, each element
    a fused chain in float32: out[r][c] = fma(a0,b0c, fma(a1,b1c, fma(a2,b2c, a3*b3c))) for c < 4 (0x18a77f2bc..2e4),
    and fma(a0,b04, fma(a1,b14, fma(a2,b24, fma(a3,b34, a4)))) for the bias column (0x18a77f370..380)."""
    out = [f32(0)] * 20
    for r in range(4):
        for c in range(5):
            acc = f32(a[r * 5 + 3]) * f32(b[15 + c]) if c < 4 else fma32(a[r * 5 + 3], b[15 + c], a[r * 5 + 4])
            for k in (2, 1, 0):
                acc = fma32(a[r * 5 + k], b[k * 5 + c], acc)
            out[r * 5 + c] = acc
    return out


def ycc_composite(white, black, saturation, fill_premultiplied):
    """CA::ColorMatrix::set_ycc_composite(float white, float black, float sat, const float fill[4]) @0x18a77f110,
    in float32. Returns the 4x5 matrix as a numpy (4, 5) float32 array (rows r, g, b, a; column 4 = bias)."""
    white, black, sat = f32(white), f32(black), f32(saturation)
    fill = [f32(c) for c in fill_premultiplied]
    A = [f32(0)] * 20; A[0] = white - black; A[4] = black; A[6] = A[12] = A[18] = f32(1)      # 0x18a77f144..174
    h = f32(0.5 - float(sat) * 0.5)                                                              # fmsub d, fcvt 0x18a77f178..184
    B = [f32(0)] * 20; B[0] = f32(1); B[6] = sat; B[9] = h; B[12] = sat; B[14] = h; B[18] = f32(1)
    C = color_matrix_concat(YCC_M2, color_matrix_concat(B, color_matrix_concat(A, YCC_M1)))    # 0x18a77f1dc, 1ec, 200
    k = f32(1) - fill[3]                                                                         # 0x18a77f210
    C = [x * k for x in C]                                                                       # 0x18a77f214..228
    C[4] = C[4] + fill[0]; C[9] = C[9] + fill[1]; C[14] = C[14] + fill[2]; C[18] = C[18] + fill[3]   # 0x18a77f22c..260
    return np.array(C, dtype=np.float32).reshape(4, 5)


def color_matrix_rows_half(F):
    """GlassBackgroundFilter packing (0x18a78b69c..760): half4(m[r][0], m[r][1], m[r][2], m[r][4]), r = 0..2."""
    return [tuple(half(F[r, c]) for c in (0, 1, 2, 4)) for r in range(3)]


@lru_cache(maxsize=3 * 8)  # face, bleed and shadow for the eight bar materials
def _material_matrix_rows(bits):
    inputs = np.frombuffer(bits, dtype=np.float32)
    return tuple(color_matrix_rows_half(ycc_composite(*inputs[:3], inputs[3:])))


def material_matrix_rows(white, black, saturation, fill):
    # Binary32 object representations preserve signed zeros and NaN payloads.
    # Every caller gets its own mutable row list; the cached half tuples are immutable.
    bits = np.asarray((white, black, saturation, *fill), dtype=np.float32).tobytes()
    return list(_material_matrix_rows(bits))


def vibrant_color_matrix_uniforms(matrix20, clamp=0.0, preserve_hue=0, gamma=2.2, gain=1.0, path='blend', state_color=(1, 1, 1, 1)):
    """vibrantColorMatrix -> the 22 numbers of both render paths (cpu_sdf_effects.md section 4).
    get_filter_color_matrix @0x18a78ddf0 (double -> float), CALayer.gain > 1 scaling of m0..m14 by
    powf(gain, 1/gamma) on the blend path (prepare_compositing_filter @0x18a792a88), state-colour scaling
    on the texture path (render_vibrant_color_matrix @0x18a791d80), uniform_swizzle_4x4_bias_matrix
    @0x18a89e6e4 (transpose), clamp = powf(inputClamp, 1/gamma), preserve_hue = (float)(int)inputClampPreserveHue.
    gamma: Context+0x258 = CGColorCurveGetGamma of the target colour space (2.2 for sRGB / P3, 1 for linear).
    Blend path (blend fn 0x2b vcm / 0x2a bcm): the 24 halves go to blend_arg[0..5] (byte 96).
    Texture path (texture fn 0x34 vcm / 0x33 bvc): the same 22 halves go to the union at byte 208."""
    cm = [f32(x) for x in matrix20]
    g = f32(gamma)
    if path == 'blend' and gain > 1.0:
        k = powf(gain, f32(1.0) / g)
        cm = [f32(x * k) if i < 15 else x for i, x in enumerate(cm)]
    if path == 'texture' and tuple(state_color) != (1, 1, 1, 1):
        r, gg, b, a = [f32(np.float16(c)) for c in state_color]
        inv = f32(1.0) / a if a > 0 else f32(0)
        sc = [r * inv] * 5 + [gg * inv] * 5 + [b * inv] * 5 + [a] * 5
        cm = [f32(x * sc[i]) for i, x in enumerate(cm)]
    cols = [cm[5 * i + j] for j in range(5) for i in range(4)]
    c = powf(clamp, f32(1.0) / g) if clamp != 0 else f32(0.0)
    h = f32(int(preserve_hue))
    return [half(x) for x in cols] + [half(c), half(h)] + ([half(0.0), half(0.0)] if path == 'blend' else [])


# =============================================================================================
# 5. GlassBackgroundFilter (glassBackground CAFilter) -> GlassBackgroundUniforms
# =============================================================================================

GLASS_BACKGROUND_DEFAULTS = {   # the defaults GlassBackgroundFilter::render @0x18a78ae94 passes to KeyValueArray::get_*_key
    'inputShadowOffset': (0.0, 10.0), 'inputFaceColorMatrixFillColor': (0, 0, 0, 0), 'inputFaceColorMatrixWhite': 1.0,
    'inputFaceColorMatrixBlack': 0.0, 'inputFaceColorMatrixSaturation': 1.0, 'inputBleedColorMatrixFillColor': (0, 0, 0, 0),
    'inputBleedColorMatrixWhite': 1.0, 'inputBleedColorMatrixBlack': 0.0, 'inputBleedColorMatrixSaturation': 1.0,
    'inputShadowColorMatrixFillColor': (0, 0, 0, 0), 'inputMaxHeadroom': 1.2, 'inputSDRShadowOpacity': 0.0,
    'inputShadowColorMatrixWhite': 1.0, 'inputShadowColorMatrixBlack': 0.0, 'inputShadowColorMatrixSaturation': 1.0,
    'inputInnerRefractionAmount': -150.0, 'inputInnerRefractionHeight': 60.0, 'inputOuterRefractionAmount': 100.0,
    'inputOuterRefractionHeight': 50.0, 'inputRefractionDistance0': -11.0, 'inputRefractionDistance1': -3.0,
    'inputBlurRadius': 30.0, 'inputBleedBlurRadius': 100.0, 'inputBleedAmount': 400.0, 'inputBleedHeight': 500.0,
    'inputShadowAmount': 200.0, 'inputShadowHeight': 250.0, 'inputShadowBlurRadius': 25.0, 'inputShadowRadius': 25.0,
    'inputBlurOpacity0': 1.0, 'inputBlurOpacity1': 0.1, 'inputBlurOpacity2': 0.1, 'inputBlurOpacity3': 0.4,
    'inputBlurDistance0': -450.0, 'inputBlurDistance1': -3.0, 'inputBlurDistance2': -0.0, 'inputBlurDistance3': 0.0,
    'inputBleedDistance0': -400.0, 'inputBleedDistance1': -42.0, 'inputBleedOpacity': 0.2, 'inputFaceOpacity': 1.0,
    'inputBleedDarkenBlend': 0, 'inputShadowDistanceOffset': -50.0, 'inputShadowOpacity': 1.0, 'inputRefractionOpacity': 0.75,
    'inputShadowVibrancyContribution': 1.0, 'inputSDRHoldingToneEnabled': 0, 'inputSDRGradientDistance0': -2.5,
    'inputSDRGradientDistance1': -1.5, 'inputSDRHoldingToneWhite': 0.97, 'inputClamp': 0.0, 'inputClampPreserveHue': 0,
}
_INT_INPUTS = ('inputBleedDarkenBlend', 'inputSDRHoldingToneEnabled', 'inputClampPreserveHue')


def _gb_get(inputs, key):
    v = inputs.get(key)
    if v is None or isinstance(v, str):
        return GLASS_BACKGROUND_DEFAULTS[key]
    if key in _INT_INPUTS:
        return int(math.trunc(float(v))) if math.isfinite(float(v)) else 0      # KeyValueArray::get_int_key: fcvtzs
    return v


def context_max_scale(M, flags=0x10, stored=1.0, m15=1.0):
    """0x18a78af08..f84: largest axis scale of the current transform (doubles m0, m1, m4, m5)."""
    if not (flags & 0x10):
        return stored
    m0, m1, m4, m5 = M
    a = m4 * m4 + m5 * m5
    b = m0 * m0 + m1 * m1
    if m15 != 1.0:
        k = 1.0 / (m15 * m15); a *= k; b *= k
    if a != 1.0 or b != 1.0:
        a, b = math.sqrt(a), math.sqrt(b)
    return b if b > a else a


def glass_background_uniforms(inputs, source_scale, source_texture_size, M=(1.0, 0.0, 0.0, 1.0), headroom=1.0, gamma=2.2,
                              sdf=True, source_scale1=None, source_texture_size1=None, debug_clamp=0.0, debug_hue=False,
                              sdf_transform=None):
    """CA::OGL::GlassBackgroundFilter::render @0x18a78ae94: every GlassBackgroundUniforms field as float32.
    inputs: filter inputs as stored (colours premultiplied, see premultiply()); source_scale = surfScale[0] =
    the pyramid sample scale; source_texture_size = pyramid texture size; M = (m0, m1, m4, m5) of the current
    transform; headroom = the display headroom (Update+0x164; 1 on SDR); gamma = Context+0x258.
    sdf_transform is the SDF layer's stored 2x2; None retains the existing equal-transform default."""
    g = lambda k: _gb_get(inputs, k)
    F = {}
    sc = f32(source_scale)
    W, H = source_texture_size
    mf = [f32(M[0]), f32(M[2]), f32(M[1]), f32(M[3])]                  # (m0, m4, m1, m5)
    den = [f32(W), f32(W), f32(H), f32(H)]
    zero = [m * f32(0.0) for m in (mf[2], mf[3], mf[0], mf[1])]
    F['displacement_mat'] = [f32(m * sc / d) + z for m, d, z in zip(mf, den, zero)]   # 0x18a78affc.., fdiv 0x18a78b834
    F['inner_refraction_amount'] = f32(g('inputInnerRefractionAmount'))
    F['inner_refraction_inv_height'] = f32(ddiv(1.0, g('inputInnerRefractionHeight')))
    F['outer_refraction_amount'] = f32(g('inputOuterRefractionAmount'))
    F['outer_refraction_inv_height'] = f32(ddiv(1.0, g('inputOuterRefractionHeight')))
    F['refraction_threshold0'] = f32(g('inputRefractionDistance0'))
    F['refraction_threshold1'] = f32(g('inputRefractionDistance1'))
    k = f32(context_max_scale(M) * float(sc)) * f32(1.6)               # 0x18a78b158, 0x18a78b784
    bo = inputs.get('inputBleedOpacity', 1.0)
    so = inputs.get('inputShadowOpacity', 1.0)
    bleedR = g('inputBleedBlurRadius') * 0.5 if float(bo) > 0 else 0.0   # helpers read the opacities with default 1
    shadowR = g('inputShadowBlurRadius') * 0.5 if float(so) > 0 else 0.0
    F['blur_radius'] = f32(g('inputBlurRadius')) * k
    F['edge_bleed_blur_radius'] = f32(bleedR) * k
    F['edge_bleed_amount'] = f32(g('inputBleedAmount'))
    F['edge_bleed_inv_height'] = f32(ddiv(1.0, g('inputBleedHeight')))
    F['shadow_amount'] = f32(g('inputShadowAmount'))
    F['shadow_inv_height'] = f32(ddiv(1.0, g('inputShadowHeight')))
    off = g('inputShadowOffset')
    F['shadow_offset'] = glass_shadow_offset(off, M, sdf=sdf, sdf_transform=sdf_transform,
                                            source_scale=source_scale1, source_size=source_texture_size1)
    F['shadow_blur_radius'] = k * f32(shadowR)
    F['shadow_inv_radius'] = f32(ddiv(1.0, g('inputShadowRadius')))
    maxH = f32(g('inputMaxHeadroom'))                                   # headroom factor t (0x18a78b258..2a8)
    hr = f32(headroom)
    t = f32(1.0)
    if maxH > f32(1.0000001):
        m = maxH if hr > maxH else hr
        with np.errstate(all='ignore'):
            t = (f32(0.0) if m < f32(1.0) else m - f32(1.0)) / (maxH - f32(1.0))
    sfill = [f32(c) for c in g('inputShadowColorMatrixFillColor')]
    sdr = f32(g('inputSDRShadowOpacity'))
    if sdr > f32(0.0):
        sfill[3] = sfill[3] + fmsub32(t, sdr, sdr)                        # 0x18a78b2cc..300
    F['face_cm'] = material_matrix_rows(g('inputFaceColorMatrixWhite'), g('inputFaceColorMatrixBlack'),
                                        g('inputFaceColorMatrixSaturation'), g('inputFaceColorMatrixFillColor'))
    F['bleed_cm'] = material_matrix_rows(g('inputBleedColorMatrixWhite'), g('inputBleedColorMatrixBlack'),
                                         g('inputBleedColorMatrixSaturation'), g('inputBleedColorMatrixFillColor'))
    F['shadow_cm'] = material_matrix_rows(g('inputShadowColorMatrixWhite'), g('inputShadowColorMatrixBlack'),
                                          g('inputShadowColorMatrixSaturation'), sfill)
    F['shadow_contribution'] = f32(g('inputShadowVibrancyContribution'))
    F['shadow_face_opacity'] = sfill[3]
    b = [f32(g('inputBlurOpacity%d' % i)) for i in range(4)]
    F['blur_alpha0'], F['blur_alpha1'], F['blur_alpha2'], F['blur_alpha3'] = b[0], b[0] - b[1], b[1] - b[2], b[2] - b[3]
    for i in range(4):
        F['blur_dist%d' % i] = f32(g('inputBlurDistance%d' % i))
    F['edge_bleed_dist0'] = f32(g('inputBleedDistance0'))
    F['edge_bleed_dist1'] = f32(g('inputBleedDistance1'))

    def clamp01(x):                                                     # fcmgt/bsl + fcmlt/bic
        x = f32(1.0) if x > f32(1.0) else x
        return f32(0.0) if x < f32(0.0) else x
    F['edge_bleed_opacity'] = clamp01(f32(g('inputBleedOpacity')))
    F['face_opacity'] = clamp01(f32(g('inputFaceOpacity')))
    F['bleed_darken'] = [f32(1.0), f32(0.0)] if g('inputBleedDarkenBlend') != 0 else [f32(-1.0), f32(1.0)]
    F['shadow_dist_offset'] = f32(g('inputShadowDistanceOffset'))
    F['shadow_opacity'] = clamp01(f32(g('inputShadowOpacity')))
    F['refraction_opacity'] = f32(g('inputRefractionOpacity'))
    F['holding_tone_opacity'] = (f32(1.0) - t) if g('inputSDRHoldingToneEnabled') != 0 else f32(0.0)
    F['sdr_shadow_dist0'] = f32(g('inputSDRGradientDistance0'))
    F['sdr_shadow_dist1'] = f32(g('inputSDRGradientDistance1'))
    base = f32(debug_clamp) if f32(debug_clamp) != f32(0.0) else f32(g('inputClamp'))
    F['clamp_limit'] = powf(base, f32(1.0) / f32(gamma))                 # bl powf 0x18a78b8ac
    F['preserve_hue'] = f32(1.0) if debug_hue else f32(g('inputClampPreserveHue'))
    F['sdr_white_value'] = f32(g('inputSDRHoldingToneWhite'))
    F['x86_workaround'] = f32(0.0)
    inner, outer = F['inner_refraction_amount'], F['outer_refraction_amount']
    F['complex_refraction'] = f32(1.0 if (outer != 0 or inner != 0 or b[0] != b[1] or b[1] != b[2] or b[2] != b[3]) else 0.0)
    F['_pad'] = [f32(0.0)] * 3
    bleed_on = float(g('inputBleedOpacity')) > 0                        # 0x18a78ba58..: re-read with default 0.2
    F['texture_function'] = (0x45 if bleed_on else 0x47) if sdf else (0x44 if bleed_on else 0x46)
    F['shader'] = {0x44: 'glass_background', 0x45: 'glass_background_sdf', 0x46: 'glass_background_no_bleed',
                   0x47: 'glass_background_sdf_no_bleed'}[F['texture_function']]
    return F


GB_FLOAT_FIELDS = ['displacement_mat', 'inner_refraction_amount', 'inner_refraction_inv_height', 'outer_refraction_amount',
                   'outer_refraction_inv_height', 'refraction_threshold0', 'refraction_threshold1', 'blur_radius',
                   'edge_bleed_blur_radius', 'edge_bleed_amount', 'edge_bleed_inv_height', 'shadow_amount', 'shadow_inv_height',
                   'shadow_offset', 'shadow_blur_radius', 'shadow_inv_radius']
GB_HALF_FIELDS = ['blur_alpha0', 'blur_alpha1', 'blur_alpha2', 'blur_alpha3', 'blur_dist0', 'blur_dist1', 'blur_dist2', 'blur_dist3',
                  'edge_bleed_dist0', 'edge_bleed_dist1', 'edge_bleed_opacity', 'face_opacity', 'bleed_darken', 'shadow_dist_offset',
                  'shadow_opacity', 'refraction_opacity', 'holding_tone_opacity', 'sdr_shadow_dist0', 'sdr_shadow_dist1',
                  'clamp_limit', 'preserve_hue', 'sdr_white_value', 'x86_workaround', 'complex_refraction', '_pad']


def pack_glass_background_lph(F):
    """The _lph encoding (texture_function_info rows 0x44..0x47: f5x4, f5x4, h5x4, h2x4 descriptors, encoded
    by MetalContext::draw @0x18a822094): 216 bytes, after the 48-byte SdfFragmentUniforms of the _sdf variants."""
    out = b''
    for n in GB_FLOAT_FIELDS:
        v = F[n] if isinstance(F[n], list) else [F[n]]
        out += struct.pack('<%df' % len(v), *[float(x) for x in v])
    for n in ('face_cm', 'bleed_cm', 'shadow_cm'):
        for r in F[n]:
            out += np.array(r, dtype=np.float16).tobytes()
    out += struct.pack('<2f', float(F['shadow_contribution']), float(F['shadow_face_opacity']))
    for n in GB_HALF_FIELDS:
        v = F[n] if isinstance(F[n], list) else [F[n]]
        out += np.array([half(x) for x in v], dtype=np.float16).tobytes()
    return out


def glass_shadow_offset(offset, current, *, sdf=True, sdf_transform=None, source_scale=None, source_size=None):
    """GlassBackgroundFilter::render 0x18a78b04c..144, preserving its SIMD arithmetic order.

    Both transforms are (m0, m1, m4, m5). The SDF equality test compares their float32 conversions;
    unequal transforms take the float32 inverse/reprojection path, including singular results.
    The texture-SDF path rounds the matrix to float32, widens it, and uses a double FMA before
    narrowing/scaling/dividing. This must not be replaced with an unfused double matrix product.
    """
    a, b, c, d = [f32(v) for v in current]
    if not sdf:
        if source_scale is None or source_size is None:
            raise ValueError('texture-SDF shadow offset requires source scale and size')
        x, y = (float(v) for v in offset)
        transformed = [f32(_fma64(float(a), x, _arm_mul64(y, float(c)))),
                       f32(_fma64(float(d), y, _arm_mul64(x, float(b))))]
        with np.errstate(all='ignore'):
            return [_arm_div32(_arm_mul32(v, -f32(source_scale)), f32(size)) for v, size in zip(transformed, source_size)]
    stored = current if sdf_transform is None else sdf_transform
    A, B, C, D = [f32(v) for v in stored]
    x, y = [f32(v) for v in offset]
    if all(u == v for u, v in zip((a, b, c, d), (A, B, C, D))):
        return [-x, -y]                                      # 0x18a78b088, equal branch +0xb140
    with np.errstate(all='ignore'):
        determinant = fma32(A, D, -_arm_mul32(C, B))         # +0xb0b8..c8, one product rounded first
        inverse = _arm_div32(f32(1.0), determinant)          # +0xb0d0
        v3 = [_arm_mul32(C, inverse), _arm_mul32(B, inverse)]
        v4 = [_arm_mul32(D, inverse), _arm_mul32(A, inverse)]
        first = [fma32(b, v3[0], -_arm_mul32(v4[0], a)), fma32(a, v3[1], -_arm_mul32(v4[1], b))]
        second = [fma32(c, v4[0], -_arm_mul32(v3[0], d)), fma32(d, v4[1], -_arm_mul32(v3[1], c))]
        return [fma32(second[i], -y, _arm_mul32(first[i], x)) for i in (0, 1)]


def _fma64(a, b, c):
    """AArch64 FMADD (double): a*b + c with one rounding."""
    cbits = struct.unpack('<Q', struct.pack('<d', float(c)))[0]
    if ((a == 0 and math.isinf(b)) or (b == 0 and math.isinf(a))) and (cbits & 0x7fffffffffffffff) >= 0x7ff8000000000000:
        return math.nan
    nan = _arm_nan64(c, a, b)
    if nan is not None:
        return nan
    try:
        return math.fma(float(a), float(b), float(c))
    except ValueError:
        return math.nan
    except OverflowError:
        return math.copysign(math.inf, float(a) * float(b))


def _fnmsub32(a, b, c):
    """AArch64 FNMSUB (single): a*b - c with one rounding."""
    return _frac_to_f32(Fraction(float(f32(a))) * Fraction(float(f32(b))) - Fraction(float(f32(c))))


def glass_background_quad(inputs, source_origin, source_size, sdf_origin, source_scale, sdf_scale=1.0, scale=1.0,
                          M=(1.0, 0.0, 0.0, 1.0)):
    """Quad of the glass background when the SDF comes from a texture (texture functions 0x44 / 0x46, several
    elements): GlassBackgroundFilter::render @0x18a78ae94, 0x18a78bda0..c14c (one quad per clip rect).
    source_origin / source_size: the pyramid surface's origin and content size (its bounds, in pyramid texels);
    sdf_origin: the SDF surface's integer origin; source_scale / sdf_scale = surfScale[0] / surfScale[1];
    scale: the render scale argument (1 for a 1x layer). Returns (positions, texcoord0, texcoord1) of the
    4 vertices in array_rect order (x0,y0), (x1,y0), (x1,y1), (x0,y1): target px, source texels
    relative to the source origin, and SDF-surface texels.
    The GB field shadow_contribution (inputShadowVibrancyContribution) selects the extent: when it is
    non-zero, the quad is the source rect. When it is zero, the quad is the union of the source rect and the
    same rect grown by max(0, 5.6*inputShadowRadius - |outer refraction|) and shifted by the transformed
    inputShadowOffset."""
    g = lambda k: _gb_get(inputs, k)
    k = f32(f32(scale) / f32(source_scale))                            # [sp+0x2c] / surfScale[0]
    s11 = f32(f32(sdf_scale) / f32(source_scale))
    ox0, oy0 = source_origin
    cw, ch = source_size
    ox1, oy1 = sdf_origin
    if f32(g('inputShadowVibrancyContribution')) != f32(0.0):          # 0x18a78bdbc..be1c
        x0, y0 = f32(k * f32(ox0)), f32(k * f32(oy0))
        x1, y1 = f32(k * f32(cw + ox0)), f32(k * f32(ch + oy0))
        t0 = [(f32(0), f32(0)), (f32(cw), f32(0)), (f32(cw), f32(ch)), (f32(0), f32(ch))]
        a, b = _fnmsub32(s11, f32(ox0), f32(ox1)), _fnmsub32(s11, f32(oy0), f32(oy1))
        c, d = _fnmsub32(s11, f32(cw + ox0), f32(ox1)), _fnmsub32(s11, f32(ch + oy0), f32(oy1))
    else:                                                               # 0x18a78be24..c050
        ox, oy = float(f32(f32(ox0) * k)), float(f32(f32(oy0) * k))
        vw, vh = f32(f32(cw) * k), f32(f32(ch) * k)
        w, h = float(vw), float(vh)
        outer = abs(float(f32(g('inputOuterRefractionAmount'))))
        shr = float(g('inputShadowRadius'))
        d3 = _fma64(shr, 5.6, -outer)                                   # fnmsub: shR*5.6 - |outer|
        grow = -0.0 if d3 < 0 else _fma64(-shr, 5.6, outer)             # fnmadd: -(shR*5.6) + |outer|
        gx, gy, gw, gh = ox, oy, w, h
        if max(w, h) < FLT_MAX_D and min(w, h) > 0:
            gx, gy = grow + ox, grow + oy
            gw, gh = w - (grow + grow), _fma64(grow, -2.0, h)
            if min(gw, gh) <= 0:
                gw = gh = 0.0
        off = g('inputShadowOffset')
        tx = float(f32(_fma64(M[1], off[1], off[0] * M[0])))            # fmul.2d + fmla.2d, then fcvtn
        ty = float(f32(_fma64(M[2], off[0], off[1] * M[3])))
        gx, gy = gx + tx, gy + ty
        empty0, emptyg = (vw <= 0 or vh <= 0), (gw <= 0 or gh <= 0)
        if not empty0 and not emptyg:
            ux0, uy0 = min(ox, gx), min(oy, gy)
            ux1, uy1 = max(ox + w, gx + gw), max(oy + h, gy + gh)
            ox, oy, w, h = ux0, uy0, ux1 - ux0, uy1 - uy0
        elif empty0 and not emptyg:
            ox, oy, w, h = gx, gy, gw, gh
        r = 1.0 / float(k)
        x0, y0, x1, y1 = f32(ox), f32(oy), f32(w + ox), f32(h + oy)
        u0 = float(Fraction(ox) * Fraction(r) - Fraction(float(f32(ox0))))          # fnmsub d (unrounded below)
        v0 = float(Fraction(r) * Fraction(oy) - Fraction(float(f32(oy0))))          # fmla d
        t0 = [(f32(u0), f32(v0)), (f32(_fma64(w, r, u0)), f32(v0)), (f32(_fma64(w, r, u0)), f32(_fma64(h, r, v0))),
              (f32(u0), f32(_fma64(h, r, v0)))]
        d2, d4 = r * ox, r * oy
        a = f32(float(Fraction(d2) * Fraction(float(s11)) - Fraction(float(f32(ox1)))))
        b = f32(float(Fraction(d4) * Fraction(float(s11)) - Fraction(float(f32(oy1)))))
        c = f32(float(Fraction(_fma64(w, r, d2)) * Fraction(float(s11)) - Fraction(float(f32(ox1)))))
        d = f32(float(Fraction(_fma64(h, r, d4)) * Fraction(float(s11)) - Fraction(float(f32(oy1)))))
    pos = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    t1 = [(a, b), (c, b), (c, d), (a, d)]
    return pos, t0, t1


FLT_MAX_D = 1.7976931348623157e308


def encoder_equal_lph(staged, uploaded):
    """MetalContext::draw's fragment-uniform encoder (0x18a823284..298 for floats, 0x18a8232c0..2d8 for halves)
    stores a value only when fcmp says it differs from what the uniform block already holds, so a staged -0.0
    over a held +0.0 (or the reverse) is not written. This compares a staged GlassBackgroundUniforms (_lph) block
    with an uploaded one under that rule: bit-equal, or equal under fcmp (only zeros of opposite sign)."""
    layout = [('f', 0, 80), ('e', 80, 152), ('f', 152, 160), ('e', 160, len(staged))]
    for fmt, a, b in layout:
        n = 4 if fmt == 'f' else 2
        for o in range(a, b, n):
            x, y = staged[o:o + n], uploaded[o:o + n]
            if x != y and not (struct.unpack('<' + fmt, x)[0] == struct.unpack('<' + fmt, y)[0]):
                return False
    return True


def pack_sdf_fragment_uniforms(u):
    """SdfFragmentUniforms {float4 arg; float4 tr; float4 arg2;} (48 bytes)."""
    return struct.pack('<12f', *[float(x) for x in (*u['arg'], *u['tr'], *u['arg2'])])


def edr_scale(dst_headroom=1.0, state_scale=None, gamma=2.2):
    """MetalContext::encode_edr_resolve @0x18a825434: fragment buffer 6 = half(powf(e, 1/gamma))."""
    e = f32(dst_headroom) * (f32(state_scale) if state_scale is not None else f32(1.0))
    return half(powf(e, f32(1.0) / f32(gamma)))


# =============================================================================================
# 6. SDF effects (CASDF*Effect) -> the Uniform<half> union at byte 208 (CA::OGL::SDFNode::apply @0x18a859fb4)
# =============================================================================================

GLOBAL_LIGHT_COS_SIN = (0.0, 1.0)   # Update::Update 0x18a7aec28..c54: angle pi/2; opacity, spread, height NaN (no override)


def global_light_layer_angle(light_cos_sin=GLOBAL_LIGHT_COS_SIN, M=(1.0, 0.0, 0.0, 1.0)):
    """Exact prepare_layer0x18a7a3fbc..40a4 and Apple atan2f, including singular transforms.

    See lg_trig for the complete float/double instruction sequence and native
    result-bit qualification; the light direction remains an explicit input.
    """
    import lg_trig
    return lg_trig.global_light_layer_angle(light_cos_sin, M)


def _light_opacity(o):
    return 1.0 if math.isnan(o) else (0.0 if o < 0 else (1.0 if o > 1 else o))


def key_fill_highlight_params(e, effect_offset=0.0, opacity=1.0, global_light=False, light_angle=math.pi / 2,
                              light_overrides=(math.nan, math.nan, math.nan)):
    """CASDFKeyFillHighlightEffect (texture fn 0x42): {half4 params[3]; half4 color0; half4 color1} = 20 halves.
    Colours are CGColors (r, g, b, a), premultiplied here.
    global_light (effect.global): light_angle = global_light_layer_angle(...) (pi/2 with CARenderer defaults), and
    light_overrides = the Update's (opacity, spread, height), NaN = no override (SDFNode::apply 0x18a85a418..458,
    0x18a85ac64..c88): angles = (float)((L + pi/2) + keyAngle / fillAngle) in double; opacity clamped to [0, 1]
    multiplies both colours; spread and height replace key and fill spread / height before scale and offset."""
    kA, fA = e['keyAngle'], e['fillAngle']
    kH, fH, kS, fS = e['keyHeight'], e['fillHeight'], e['keySpread'], e['fillSpread']
    g = 1.0
    if global_light:
        kA = float(f32((light_angle + math.pi / 2) + float(f32(kA))))
        fA = float(f32((light_angle + math.pi / 2) + float(f32(fA))))
        lo, ls, lh = light_overrides
        g = _light_opacity(lo)
        if not math.isnan(lh):
            kH = fH = lh
        if not math.isnan(ls):
            kS = fS = ls
    kh = fma32(e.get('keyHeightScale', 1.0), kH, e.get('keyHeightOffset', 0.0))
    ks = fma32(e.get('keySpreadScale', 1.0), kS, e.get('keySpreadOffset', 0.0))
    fh = fma32(e.get('fillHeightScale', 1.0), fH, e.get('fillHeightOffset', 0.0))
    fs = fma32(e.get('fillSpreadScale', 1.0), fS, e.get('fillSpreadOffset', 0.0))
    ka = f32(ddiv(1.0, float(f32(e['keyAmount']))) - 2.0)
    fa = f32(ddiv(1.0, float(f32(e['fillAmount']))) - 2.0)
    ksin, kcos = lg_trig.sincosf(kA)  # Native paired call0x18a85ad74; spreads use separate cosf.
    fsin, fcos = lg_trig.sincosf(fA)  # 0x18a85ad90
    p = [kh, lg_trig.cosf(ks), ka, ksin, -kcos, fh, lg_trig.cosf(fs), fa, fsin, -fcos, e['curvature'], effect_offset]
    c0 = tuple(f32(x) * f32(opacity) * f32(g) for x in premultiply(e['keyColor']))
    c1 = tuple(f32(x) * f32(opacity) * f32(g) for x in premultiply(e['fillColor']))
    return [half(x) for x in p] + [half(x) for x in c0] + [half(x) for x in c1]


def glass_highlight_params(e, effect_offset=0.0, opacity=1.0, global_light=False, light_angle=math.pi / 2,
                           light_overrides=(math.nan, math.nan, math.nan)):
    """CASDFGlassHighlightEffect (texture fn 0x40): {params0, params1, color}; amount and curvature are
    clamped to [0,1] by -[CASDFGlassHighlightEffect configureLayer:] (not by the animation path).
    global_light: angle = (float)((angle + pi/2) + L) in double, the Update's height / spread replace the effect's and its
    opacity (clamped) multiplies the colour (SDFNode::apply 0x18a85a32c..39c); arguments as key_fill_highlight_params."""
    amt = min(max(e['amount'], 0.0), 1.0)
    cur = min(max(e['curvature'], 0.0), 1.0)
    H, S = e['height'], e['spread']
    A = float(f32(e['angle']))
    g = 1.0
    if global_light:
        A = float(f32((A + math.pi / 2) + light_angle))
        lo, ls, lh = light_overrides
        if not math.isnan(lh):
            H = lh
        if not math.isnan(lo):
            g = _light_opacity(lo)
        if not math.isnan(ls):
            S = ls
    c = lg_trig.cosf(S)  # 0x18a85abb8
    if f32(c) == f32(-1.0) and f32(amt) == f32(1.0):
        c = float(f32(c)) - 0.01                                        # 0x18a85abbc..be0
    col = tuple(f32(x) * f32(opacity) * f32(g) for x in premultiply(e['color']))
    sine, cosine = lg_trig.sincosf(A)  # 0x18a85ac24
    return [half(x) for x in [H, c, sine, -cosine, ddiv(1.0, float(f32(amt))) - 2.0, cur, effect_offset, 0.0]] + \
        [half(x) for x in col]


def glass_displacement_params(e, effect_offset=0.0):
    """CASDFGlassDisplacementEffect (texture fn 0x41)."""
    cur = min(max(e['curvature'], 0.0), 1.0)
    A = float(f32(e['angle']))
    sine, cosine = lg_trig.sincosf(A)  # 0x18a85a750
    return [half(x) for x in [e['height'], cur, effect_offset, e['maskOffset'], cosine, sine, 0, 0]]


def fill_params(e, effect_offset=0.0, opacity=1.0):
    """CASDFFillEffect (texture fn 0x3b)."""
    return [half(x) for x in [effect_offset, 0, 0, 0] + [f32(c) * f32(opacity) for c in premultiply(e['color'])]]


def shadow_params(e, effect_offset=0.0, opacity=1.0):
    """CASDFShadowEffect (texture fn 0x3e, 0x3f with punchout). The quads are offset by the transformed offset."""
    return [half(x) for x in [_arm_div32(-1.0, e['radius']), 0.0, effect_offset, 1.0 if e.get('invert') else -1.0] +
            [f32(c) * f32(opacity) for c in premultiply(e['color'])]]


def gradient_contour_params(e, effect_offset=0.0, flipped=False):
    """CASDFGradientContourEffect (texture fn 0x3d, texture path only)."""
    A = e['angle']; s12 = e['shadowGradientStart']; s10 = e['shadowGradientEnd']
    c0, c1 = premultiply(e['startColor']), premultiply(e['endColor'])
    if flipped:
        A = -A; s12 = 1 - s10; s10 = 1 - e['shadowGradientStart']; c0, c1 = c1, c0
    sine, cosine = lg_trig.sincosf(A)  # 0x18a85a908
    p = [effect_offset, _arm_div32(-1.0, e['radius']), s12, s10, e['shadowEffectOffset'], e['shadowAlpha'], 0.0, e['gradientOffset'],
         sine, cosine, 0, 0]
    return [half(x) for x in p] + [half(x) for x in c0] + [half(x) for x in c1]


def gradient_params(locations, effect_offset=0.0, color_mult=(1, 1, 1, 1)):
    """CASDFGradientEffect (texture fn 0x3c): float4 at 208, half4 at 224; the colour ramp is a texture."""
    lo, hi = (locations[0], locations[-1]) if locations else (0.0, 1.0)
    # FSUB s0,s9,s10 then FDIV s0,s1,s0, 0x18a85aac8..ad8.
    extent = fma32(-1.0, lo, hi)
    return [float(f32(x)) for x in [effect_offset, lo, hi, _arm_div32(-1.0, extent)]] + [half(x) for x in color_mult]


# =============================================================================================
# 7. Lens filters (glassForeground, chromaticAberration, displacementMap / chromaticAberrationMap)
# =============================================================================================

def glass_foreground_uniforms(inputs, M, surface_scale, texture_size):
    """GlassForegroundFilter::render @0x18a78caec -> GlassForegroundUniforms (80 bytes of float).
    M = (m0, m1, m4, m5) of the current transform."""
    W, H = texture_size
    s = f32(surface_scale)
    g = lambda k, d: inputs.get(k, d)
    ab, rf = float(f32(g('inputAberrationAngle', 0.0))), float(f32(g('inputRefractionAngle', 0.0)))
    # FCVTN/ZIP, FMUL, FDIV, then FADD at0x18a78cb60..b9c/cd28.
    # The rotated matrix*0 term is observable for signed zero and nonfinite inputs.
    ordered = tuple(f32(M[i]) for i in (0, 2, 1, 3))
    mat = tuple(fma32(1.0, _arm_mul32(ordered[(i + 2) % 4], 0.0),
                     _arm_div32(_arm_mul32(ordered[i], s), f32(dim)))
                for i, dim in enumerate((W, W, H, H)))
    absin, abcos = lg_trig.sincosf(ab)  # 0x18a78cc54
    rfsin, rfcos = lg_trig.sincosf(rf)  # 0x18a78cce0
    vals = [*mat, g('inputRefractionAmount', -150.0), ddiv(1.0, g('inputRefractionHeight', 100.0)), g('inputRefractionOffset', -10.0),
            g('inputAberrationAmount', -15.0), ddiv(1.0, g('inputAberrationHeight', 20.0)), g('inputAberrationOffset', 0.0),
            abcos, absin, g('inputEdgeStart', -4.5), g('inputEdgeEnd', -3.0), g('inputEdgeOpacityStart', 0.0),
            g('inputEdgeOpacityEnd', 1.0), rfcos, rfsin, 0.0, 0.0]
    return [f32(v) for v in vals]


def chromatic_aberration_uniforms(inputs, axis_scale, surface_scale, texture_size, content_size):
    """ChromaticAberrationFilter::render @0x18a78a174 (_lph layout: half2 r/g/b offsets, float2 uv_min/uv_max)."""
    k = (axis_scale[0] * surface_scale, axis_scale[1] * surface_scale)
    off = lambda key: tuple(half(-k[i] * inputs.get(key, (0, 0))[i] / texture_size[i]) for i in (0, 1))
    if inputs.get('inputExtendEdges', 0):
        lo, hi = (-math.inf, -math.inf), (math.inf, math.inf)
    else:
        lo = (0.5 / texture_size[0], 0.5 / texture_size[1])
        hi = ((content_size[0] - 0.5) / texture_size[0], (content_size[1] - 0.5) / texture_size[1])
    return dict(r_offset=off('inputRedOffset'), g_offset=off('inputGreenOffset'), b_offset=off('inputBlueOffset'),
                uv_min=tuple(f32(v) for v in lo), uv_max=tuple(f32(v) for v in hi))


def surface_pair_quad(src_origin, src_size, surf1_origin, scale, surf_scale0, surf_scale1=1.0):
    """The single quad of GlassForegroundFilter::render's texture-SDF path (0x18a78ce08..f84) and of
    SampleMapFilter::render's map-sublayer path (0x18a78d840..9b4): array_rect over the source surface, with tc1 in the
    second surface (the SDF texture / the rendered map sublayer). src_origin/src_size: the source surface's integer
    origin and size (+0x30/+0x38); surf1_origin: the second surface's origin. All float32:
    k = scale / surfScale0, r = surfScale1 / surfScale0; pos = k * float(corner) with integer corner sums;
    tc0 = corner offset (0/w, 0/h); tc1 = fnmsub(r, float(corner), float(o1)) = fma(r, corner, -o1), one rounding.
    Returns [(pos(x, y), tc0, tc1)] for the vertices (x0,y0), (x1,y0), (x1,y1), (x0,y1)."""
    k = f32(f32(scale) / f32(surf_scale0))
    r = f32(f32(surf_scale1) / f32(surf_scale0))
    x0, y0 = int(src_origin[0]), int(src_origin[1])
    w, h = int(src_size[0]), int(src_size[1])
    X = (f32(x0), f32(x0 + w)); Y = (f32(y0), f32(y0 + h))
    o1x, o1y = f32(surf1_origin[0]), f32(surf1_origin[1])
    out = []
    for i, j in ((0, 0), (1, 0), (1, 1), (0, 1)):
        pos = (f32(k * X[i]), f32(k * Y[j]))
        tc0 = (f32(w if i else 0), f32(h if j else 0))
        tc1 = (f32(fma32(r, X[i], -o1x)), f32(fma32(r, Y[j], -o1y)))
        out.append((pos, tc0, tc1))
    return out


def sample_map_uniforms(inputs, M, surface_scale, texture_size, content_size):
    """SampleMapFilter::render @0x18a78d3b0 (displacementMap 0x2c, chromaticAberrationMap 0x2b)."""
    W, H = texture_size
    a = inputs.get('inputAmount', 1.0)
    k = surface_scale * a
    mat = (M[0] * k / W, M[2] * k / W, M[1] * k / H, M[3] * k / H)
    o = inputs.get('inputOffset', (0.0, 0.0))
    if not isinstance(o, (tuple, list)):
        o = (o, o)
    return dict(mat=tuple(f32(v) for v in mat), clamp=(f32((content_size[0] - 0.5) / W), f32((content_size[1] - 0.5) / H)),
                offset=tuple(f32(v) for v in o))
