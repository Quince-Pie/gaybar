"""Host-side (CPU) model of the tinted NSGlassEffectView's tint group (extracted by the tint-anim teammate,
work/agents/tint/tinted/tools/tint_host.py), QuartzCore 1195.17 (macOS 26.6.1).

Complements liquidglass/host/lg_host.py (which covers the regular glass). Every function re-implements machine code
and cites it; validate_tint.py checks all of it against the 4 tinted replica captures (validate_host.validate_tint_captures).

The tint group (AppKit layer "@1", see diff_tinted.txt) renders as:
  1. the destIn mask layer (CASDFLayer + CASDFFillEffect, compositingFilter destIn) into its own offscreen
     ("offscreen-encoder: [@1] [group]") -- inline SDF fill draws (lg_host.fill_params / sdf_* functions);
  2. the group layer "@0" into an offscreen ("[@0] [group]"):
       a. in-place backdrop for the backdrop-aware vibrant colour matrix (memoryless attachment 1):
          clear, copy of the parent target, attachment 0 source-over;
       b. the CASDFGradientEffect draws with blend bcm (0x2a) reading attachment 1, colour ramp as image 1;
       c. the mask offscreen combined with hardware blend destIn (texture function 3 `cim`), plus colour-0 quads
          over the rest of the group rect;
  3. the group offscreen combined into the target (texture function 3 `cim`, hardware source-over).
All rectangles are integer target pixels (the replicas render at scale 1 with an identity layer transform).
"""
import math
import struct
from fractions import Fraction

import lg_host as H
from lg_transform import Transform

BLEND_HW = {  # MetalContext::get_pipeline_descriptor @0x18a826be4 (0x18a8278a8..95c), 3-byte table @0x18a988a28:
    # blend function -> (rgb/alpha op, source factor, destination factor) as MTLBlendOperation / MTLBlendFactor
    0x03: ('add', 'one', 'oneMinusSourceAlpha'),   # sov
    0x08: ('add', 'zero', 'sourceAlpha'),          # din  (compositingFilter destIn, prepare_compositing_filter 0x18a792d00)
}


_DBL_MAX = 1.7976931348623157e308
_RASTER_LIMIT = 1073741823.0            # Context::raster_round_rect: constant @0x18a983690
_RASTER_INF = (-536870911, -536870911, 1073741823, 1073741823)   # its result above the limit (@0x18a984900)
_RASTER_BIAS = 0.498046875              # Context+0x5dc read at 0x18a756c5c (traced on every call; y bias identical, vtable+0x4d8 = 0)
SDF_CACHE_INTERVAL = 0.334              # SDFState::update_cache_eligible: constant @0x18a983fa8


def _f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def _fma(a, b, c):
    """AArch64 FMADD (double), one rounding."""
    if not all(map(math.isfinite, (a, b, c))):
        return a * b + c
    return float(Fraction(a) * Fraction(b) + Fraction(c))


class Xf:
    """2-D CA::Transform in the row-vector convention: (x, y) -> (a x + c y + tx, b x + d y + ty).  kind follows the
    flag byte (+0x90) as traced: translation only (0), uniform scale with the cached scale at +0x80 (bit 3), general
    (bit 4: rotations, non-uniform scales)."""

    def __init__(self, a=1.0, b=0.0, c=0.0, d=1.0, tx=0.0, ty=0.0):
        self.a, self.b, self.c, self.d, self.tx, self.ty = map(float, (a, b, c, d, tx, ty))

    def then(self, o):
        return Xf(self.a * o.a + self.b * o.c, self.a * o.b + self.b * o.d, self.c * o.a + self.d * o.c,
                  self.c * o.b + self.d * o.d, self.tx * o.a + self.ty * o.c + o.tx, self.tx * o.b + self.ty * o.d + o.ty)

    @property
    def kind(self):
        flags = self.native.flags & 31
        return 'general' if flags & 16 else 'translate' if flags == 0 else 'uniform' if flags == 8 else 'orthogonal'

    @property
    def native(self):
        return Transform.affine(self.a, self.b, self.c, self.d, self.tx, self.ty)


def apply_transform(r, T):
    """CA::Rect::apply_transform @0x18a6619d0: simple path x*s + tx (0x18a6619fc..0x18a661ab4), general path
    Mat4Impl::mat4_apply_to_rect @0x18a636bdc (corners through fma, 0x18a636d0c; bounds = min/max)."""
    return T.native.rect(r)


def pad_scale(T):
    """Scale of a CA::Transform as LayerNode::compute_dod (0x18a68f55c..0x18a68f5d0) and
    SDFElementGroupNode::compute_dod (0x18a85c130..0x18a85c1a0) take it: the cached scale unless flags bit 4, else the
    row lengths sqrt(fma(m01, m01, m00^2)), sqrt(fma(m11, m11, m10^2)), unrooted when both squares are exactly 1."""
    return T.native.pad_scale()


def raster_round_rect(r):
    """CA::OGL::Context::raster_round_rect @0x18a756bbc: floor(float32(coordinate) + bias) of both corners."""
    x, y, w, h = r
    if max(w, h) >= _RASTER_LIMIT:
        return _RASTER_INF
    b = _f32(_RASTER_BIAS)
    ix0, iy0 = math.floor(_f32(_f32(x) + b)), math.floor(_f32(_f32(y) + b))
    ix1, iy1 = math.floor(_f32(_f32(x + w) + b)), math.floor(_f32(_f32(y + h) + b))
    return (ix0, iy0, ix1 - ix0, iy1 - iy0)


def element_dod(bounds, ctm, sdf_root_xf, pad_outer, edge_aa=True):
    """CA::OGL::LayerNode::compute_dod @0x18a68ecf4 for a CASDFElementLayer's node (Layer+0x20 bits 13 and 39, set by
    prepare_layer_image's SDFElementLayer visitor @0x18a729f88).  bounds: SDFElementLayer::get_bounds @0x18a8774d0 = the
    layer bounds; ctm: the node's CTM; sdf_root_xf: the SDF root CASDFLayer's transform (its OGL::Layer+0xe8, reached
    through Layer+0xc0); pad_outer: Layer+0x68 = the root's SDFLayer::sdf_padding()[0] (SDFLayer visitor @0x18a72a034,
    inherited through Renderer::alloc_layer @0x18a686ab0).  Steps: apply_transform (0x18a68f54c); outset by
    (sx pad, sy pad) (0x18a68f604..0x18a68f64c); edge-AA floor / ceil when Layer+0x29 & 0xf (0x18a68f650..0x18a68f6a0);
    raster_round_rect (0x18a68f6b4); back to integer bounds (0x18a68f6b8..0x18a68f770)."""
    x, y, w, h = apply_transform(tuple(map(float, bounds)), ctm)
    if max(w, h) < _DBL_MAX and min(w, h) > 0:
        sx, sy = pad_scale(sdf_root_xf)
        p = _f32(pad_outer)
        ox, oy = (-sx) * p, (-sy) * p
        x, y = x + ox, y + oy
        w, h = ox * -2.0 + w, oy * -2.0 + h
        if w <= 0 or h <= 0:
            w = h = 0.0
    if edge_aa and max(w, h) < _DBL_MAX and min(w, h) > 0:
        x1, y1 = x + w, y + h
        x, y = math.floor(x), math.floor(y)
        w, h = math.ceil(x1) - x, math.ceil(y1) - y
    ix, iy, iw, ih = raster_round_rect((x, y, w, h))
    if max(iw, ih) > 0x3ffffffe:
        fw = fh = _DBL_MAX
        fx = fy = -9007199254740993.0
    else:
        fw, fh, fx, fy = float(iw), float(ih), float(ix), float(iy)
    if fw == 0 or fh == 0:
        return (0, 0, 0, 0)
    x0, y0 = math.floor(max(fx, -536870911.0)), math.floor(max(fy, -536870911.0))
    x1, y1 = math.ceil(min(fx + fw, 536870912.0)), math.ceil(min(fy + fh, 536870912.0))
    return (x0, y0, x1 - x0, y1 - y0)


def bounds_inset(r, dx, dy):
    """CA::BoundsImpl::inset @0x18a67e874."""
    x, y, w, h = r
    if max(w, h) > 0x3ffffffe or min(w, h) < 1:
        return tuple(r)
    x, y, w, h = x + dx, y + dy, w - 2 * dx, h - 2 * dy
    return (x, y, 0, 0) if (w < 1 or h <= 0) else (x, y, w, h)


def sdf_element_group_dod(child_dod, group_xf, cache_pad, own_pad):
    """CA::OGL::SDFElementGroupNode::compute_dod @0x18a85c0bc (SDF interframe-cache path): inset(child DOD,
    fcvtzs(sx d), fcvtzs(sy d)), d = (double)(float)(Layer+0x68 - sdf_padding()[0]) (0x18a85c1c8..0x18a85c1e8); on
    this path Layer+0x68 = SDFState+0x180 (prepare_layer_image 0x18a6886a4..0x18a6886ac) = max sdf_padding()[0] over the
    SDF layers sharing the element SDF (SDFState::add_copy_locked 0x18a877b88..0x18a877b94), and the element DODs under
    it (child_dod) use that same pad."""
    sx, sy = pad_scale(group_xf)
    d = _f32(_f32(cache_pad) - _f32(own_pad))
    t = lambda v: max(-2 ** 31, min(2 ** 31 - 1, int(v)))
    return bounds_inset(child_dod, t(sx * d), t(sy * d))


def sdf_cache_eligible(frame_times, copies, elements=1, min_elements=1, min_copies=2):
    """CA::Render::SDFState::update_cache_eligible @0x18a877da0 for an unchanging SDF (bounds within 2 px, transform up
    to translation): a 4-entry ring of (frame time - time of the last change), the first call counting as a change;
    eligible when all 4 entries exceed 0.334 s, elements >= the preference @0x1ecfe084c (1.0 at runtime) and copies
    (SDF layers sharing the state) >= the preference @0x1ecfe0848 (2.0 at runtime).  Returns one bool per frame."""
    ring, idx, last, out = [0.0] * 4, 0, 0.0, []
    for k, t in enumerate(frame_times):
        ring[idx] = t - last
        idx = (idx + 1) & 3
        if k == 0:
            last = t
        out.append(all(v > SDF_CACHE_INTERVAL for v in ring) and elements >= min_elements and copies >= min_copies)
    return out


def _union(a, b):
    if a[2] <= 0 or a[3] <= 0:
        return tuple(b)
    if b[2] <= 0 or b[3] <= 0:
        return tuple(a)
    x0, y0 = min(a[0], b[0]), min(a[1], b[1])
    return (x0, y0, max(a[0] + a[2], b[0] + b[2]) - x0, max(a[1] + a[3], b[1] + b[3]) - y0)


def _clip(roi, dod):
    """prepare_layers_roi 0x18a72c5fc..0x18a72c6dc: roi ∩ DOD (size 0 when empty)."""
    if roi[2] <= 0 or roi[3] <= 0:
        return tuple(roi)
    if dod[2] <= 0 or dod[3] <= 0:
        return (roi[0], roi[1], 0, 0)
    x0, y0 = max(roi[0], dod[0]), max(roi[1], dod[1])
    x1, y1 = min(roi[0] + roi[2], dod[0] + dod[2]), min(roi[1] + roi[3], dod[1] + dod[3])
    return (x0, y0, x1 - x0, y1 - y0) if (x1 > x0 and y1 > y0) else (roi[0], roi[1], 0, 0)


def roundup64(v):
    """MetalContext::create_surface_with_properties @0x18a820290 (general path 0x18a820a88..ae0): texture size rounded
    up to the allocation granularity (preference @0x1ecfe0870, 64 when 0); see work/reports/cpu_backdrop.md 3.2."""
    return -(-int(v) // 64) * 64


def pass_extent(S, parent_end, tex):
    """RenderSurface::set_dest @0x18a854570: ext = max(0, (node+0xd0 end) - (S end)) (0x18a854954..0x18a854970) --
    node+0xd0 is the union of the ROIs handed to the node's root (prepare_layers_roi 0x18a72c56c..0x18a72c57c) spread to
    it by propagate_soft_roi @0x18a854c54 -- then MetalContext::extend_surface @0x18a821504: render-target extent =
    min(S.wh + ext + 1, texture)."""
    x, y, w, h = S
    ex, ey = max(0, parent_end[0] - (x + w)), max(0, parent_end[1] - (y + h))
    return (min(w + ex + 1, tex[0]), min(h + ey + 1, tex[1]))


def tint_surfaces(frame, gradient_distances, gradient_colors, target=(640, 420), gradient_smoothness=0.0,
                  fill_smoothness=0.0, root_transform=None, clip=None, fill_cache_pad=None):
    """Offscreen rects of the tint group from the decoded damage / ROI / set_dest rules (work/reports/tint_dod.md).

    frame: the glass element frame in the tint CASDFLayers' coordinates (x, y, w, h); root_transform: Xf of those
    layers to the render target (None = identity, the replicas); clip: the ROI handed to the tint group (None = the
    target bounds); gradient_smoothness / fill_smoothness: the two CASDFLayers' smoothness (enters sdf_padding);
    fill_cache_pad: None, or -- when the fill's element SDF is on the interframe-cache path (sdf_cache_eligible(): the
    fill portals the glass elements, shared with the glass's own SDF layers) -- that SDF state's pad, the max
    sdf_padding()[0] of the SDF layers sharing it (the glass CASDFOutputEffect layer's).

      DOD  gradient = element_dod(pad_g), fill = element_dod(pad_f)  (or sdf_element_group_dod on the cache path);
           SDFNode::compute_dod @0x18a85b394 (effect type != 5) and CombineNode::compute_dod @0x18a68eacc (+0xf4 = 3)
           pass these through; the "@0" LayerNode's DOD = their union (sublayer loop 0x18a68efb4..0x18a68f198).
      ROI  prepare_layers_roi @0x18a72bb20: group = clip ∩ DOD_group (its offscreen rect, node+0xd0 = clip);
           the fill layer gets the group ROI as its clip: mask = group ∩ DOD_fill (node+0xd0 = group).
    Result keys as before, plus the DODs."""
    fx, fy, fw, fh = map(float, frame)
    T = root_transform or Xf()
    clip = tuple(clip) if clip is not None else (0, 0) + tuple(target)
    ctm = Xf(1, 0, 0, 1, fx, fy).then(T)
    pad_f, _ = H.sdf_padding(H.FX_FILL, smoothness=fill_smoothness)
    pad_g, _ = H.sdf_padding(H.FX_GRADIENT, dict(locations=gradient_distances, colors=gradient_colors), smoothness=gradient_smoothness)
    dod_g = element_dod((0.0, 0.0, fw, fh), ctm, T, pad_g)
    if fill_cache_pad is None:
        dod_f = element_dod((0.0, 0.0, fw, fh), ctm, T, pad_f)
    else:
        dod_f = sdf_element_group_dod(element_dod((0.0, 0.0, fw, fh), ctm, T, fill_cache_pad), T, fill_cache_pad, pad_f)
    dod_group = _union(dod_g, dod_f)
    G = _clip(_clip(clip, dod_group), dod_group)
    M = _clip(_clip(G, dod_f), dod_f)
    Mt, Gt = (roundup64(M[2]), roundup64(M[3])), (roundup64(G[2]), roundup64(G[3]))
    return dict(mask=M, mask_texture=Mt, mask_extent=pass_extent(M, (G[0] + G[2], G[1] + G[3]), Mt),
                mask_mvp=H.projection_matrix(M[:2], Mt),
                group=G, group_texture=Gt, group_extent=pass_extent(G, (clip[0] + clip[2], clip[1] + clip[3]), Gt),
                group_mvp=H.projection_matrix(G[:2], Gt),
                pad_fill=pad_f, pad_gradient=pad_g, dod_fill=dod_f, dod_gradient=dod_g, dod_group=dod_group)


TRANSPARENT_SOURCE_BLENDS = (0x0, 0x1, 0x4, 0x5, 0x8, 0xa, 0xe, 0xf, 0x18, 0x19)   # clr cpy sin sot din dap sbd mul acp aml


def need_transparent_source(blend, texture_function, gstate_flags=0x400, dest_surface_flags=0x90):
    """CA::OGL::Context::need_transparent_source @0x18a649b58 (used by emit_combine @0x18a89d8ac): true when
      the gstate flag bit 10 is set (+0x50 of ctx+0x2c8; set on the root gstate by init_gstate 0x18a681c4c, inherited
      by init_gstate / copy_gstate, cleared only around render_contents_background's emit_shape 0x18a68cea4..cec0), and
      the texture function (ctx+0x10 -> +0x10) is 0x10 `bco` / 0x11 `bim`, or the blend function (+0x1f0) is one of
      0x0300c533 = {clr, cpy, sin, sot, din, dap, sbd, mul, acp, aml} (names: MetalContext::BlendFunction_codes
      @0x1e67af398), and
      there is no destination surface (ctx+0x2d8) or its byte +0x93 has neither 0x20 nor 0x40 (0x18a649bac..0x18a649bb4).
    Traced (runs/*/trace.jsonl 'nts'): the destIn combine of the mask (flags 0x508, tf 3 `cim`, blend 8 `din`, surface
    byte 0x90) -> 1; the source-over composite of the group (0x503, blend 3 `sov`) -> 0.  When it is true,
    emit_combine draws Shape::subtract(clip, clip ∩ surface) (0x18a89da6c..0x18a89dba8) with colour 0 and texture
    function 0 after the image quads -- combine_draws(transparent_outside=True)."""
    if not gstate_flags & 0x400:
        return False
    if (texture_function & 0xfe) != 0x10 and not (blend <= 0x19 and (1 << blend) & 0x0300c533):
        return False
    return dest_surface_flags is None or (dest_surface_flags & 0x60) == 0


def in_place_backdrop_draws(clip, surfaces):
    """capture_in_place_backdrop @0x18a903a58 (simple branch 0x18a9041dc..0x18a904448), called by ImagingNode::render for a
    blend-0x2a (bcm) layer drawn into an offscreen (0x18a68b0bc get(0x1b), 0x18a68b0e8 get_clip_bounds,
    0x18a68b1e8 create_surface(1, clip, 0x80f) = memoryless attachment 1, 0x18a68b3e8 push_surface, 0x18a68b3f4 call).
    clip: get_clip_bounds (integer rect, target px); surfaces: [(rect, texture_size, memoryless_index)] from the outermost
    (the target) to the current offscreen (collect_surfaces @0x18a901064).
    Returns the draws in order: (quad rect x0,y0,x1,y1, texcoords u0,v0,u1,v1 or None, texture matrix, colour, texture fn,
    blend). Draw 0 (0x18a903ab0..b68): clear, colour 0, texture fn 0. Then per surface (0x18a9042bc..438): rect = clip ∩
    surface rect, texcoords = rect - surface origin (surface px), texture fn 1 `img` (0x18a9041ec), blend unchanged for
    the outermost, 3 (sov) for the others (0x18a9042e0). Vertex colour (0,0,0,0) for every draw: the clear quad zeroes the
    colour field of vertex slots 0-3 (0x18a903b48..3b60), array_rect @0x18a649d2c writes positions only, so the state
    colour 1.0 set at 0x18a9041e0 never reaches the vertices (`img` ignores it). The clear quad's texcoords and every
    draw's texcoord1 are not written: they hold what the previous draw left (cpu-backdrop phase 3). Only the simple
    branch is modelled here; the transformed branch is in work/agents/backdrop/tools (cpu-backdrop phase 3)."""
    cx, cy, cw, ch = clip
    out = [dict(rect=(cx, cy, cx + cw, cy + ch), tex=None, color=(0, 0, 0, 0), tf=0, blend=None)]
    for k, (S, tex, mli) in enumerate(surfaces):
        x0, y0 = max(cx, S[0]), max(cy, S[1])
        x1, y1 = min(cx + cw, S[0] + S[2]), min(cy + ch, S[1] + S[3])
        if x1 <= x0 or y1 <= y0:
            continue
        out.append(dict(rect=(x0, y0, x1, y1), tex=(x0 - S[0], y0 - S[1], x1 - S[0], y1 - S[1]), texmat=(1.0 / tex[0], 1.0 / tex[1]),
                        color=(0, 0, 0, 0), tf=1, blend=None if k == 0 else 3, memoryless_index=mli))
    return out


def combine_draws(surface_rect, surface_texture, clip, color=(1, 1, 1, 1), transparent_outside=False):
    """emit_combine @0x18a89d684 (via CombineNode::apply @0x18a692f7c+144; runtime trace/t_combine/trace.jsonl: tf 3 for
    the mask [169,109,302,202] and the group [160,100,320,220]). Texture function 3 `cim` = image 0 x vertex colour
    (spec/PBGRABdinXm_TcimA2Xhfc_Isrc.ll line 77). Quads: clip ∩ surface rect with texcoords = rect - surface origin and
    vertex colour = the gstate colour (CombineNode::apply stores node+0x58 into state+8); texture matrix 1/texture size;
    LOD bias 0; nearest sampler (bind_surface filters 0). When Context::need_transparent_source (destIn), the rest of the
    clip (clip - surface rect, as CA::Shape rects: top, left, right, bottom) is drawn with colour 0 and no texture."""
    sx, sy, sw, sh = surface_rect
    cx, cy, cw, ch = clip
    x0, y0, x1, y1 = max(cx, sx), max(cy, sy), min(cx + cw, sx + sw), min(cy + ch, sy + sh)
    draws = [dict(rect=(x0, y0, x1, y1), tex=(x0 - sx, y0 - sy, x1 - sx, y1 - sy), texmat=(1.0 / surface_texture[0], 1.0 / surface_texture[1]),
                  color=color, tf=3)]
    if transparent_outside:
        X0, Y0, X1, Y1 = cx, cy, cx + cw, cy + ch
        rest = [(X0, Y0, X1, y0), (X0, y0, x0, y1), (x1, y0, X1, y1), (X0, y1, X1, Y1)]
        draws.append(dict(rects=[r for r in rest if r[2] > r[0] and r[3] > r[1]], color=(0, 0, 0, 0), tf=0))
    return draws
