"""Shape geometry of the glass layer tree (SwiftUICore; not GlassMaterialProvider): corner radius/curve of the shape
layers and the NSGlassEffectContainerView (several shapes, one material) layout.

Single view (the NSGlassEffectView cornerRadius r, frame size w x h):
  NSGlassEffectView's shape is Path(roundedRect:cornerRadius:style:) (SwiftUICore 0x22e0b3150): r == 0 (fcmp d9, #0.0;
  b.eq 0x22e0b31a4) stores Path.Storage .rect (tag 0), otherwise .roundedRect(FixedRoundedRect(rect, (r, r), style))
  (tag 2, 0x22e0b321c).  The three shape layers take
      radius = 0 for .rect, min(min(w, h) * 0.5, r) for .roundedRect      (doubles; fcsel ... mi)
      curve  = kCACornerCurveContinuous if style byte == 1 else kCACornerCurveCircular (.rect -> 0)
  face     ShapeType.init(_:) 0x22dc51b8c..0x22dc51ba4 (.rect: 0x22dc51c34) -> updateContent(layer:color:radius:style:)
           setCornerRadius 0x22dc5474c, curve 0x22dc54760
  clip     DisplayList.ViewUpdater.Platform.updateClipShapes 0x22e0f6e68..0x22e0f6e7c, curve 0x22e0f6e98
  element  SDFLayer.update(shape:size:in:backdropGroupID:) 0x22e275838..0x22e27584c, curve 0x22e275850
  GOT 0x28f9f8fd0 = kCACornerCurveContinuous, 0x28f9f8fc8 = kCACornerCurveCircular (runtime, B_gotname).
  The style is .continuous for every r > 0 in the dumps (AppKit passes RoundedCornerStyle.continuous).

Container (NSGlassEffectContainerView, views [x, y, w, h, r] in the container's AppKit (y-up) coordinates, container
size W x H, spacing s): one SDFLayer for the container, material from the ShapeMetrics of all shapes (inputs.py).
  SDFLayer.update 0x22e275418: per element setPosition: (0x22e2759b0) = the shape rect origin, setBounds: (0x22e2759c8)
  = (0, 0, w, h), radius/curve as above; smoothness := SDFShape+0x18 (0x22e2754ec -> setSmoothness: 0x22e277134, on
  every SDF group layer), mergeElements := SDFShape+0x2c bit 1 (0x22e2770c4 -> setMergeElements: 0x22e277140).
  Runtime (48 container dumps, data/v4/sd2_v4s_containers_*): shape rect origin = (x, H - y - h) (flipped hosting),
  smoothness == spacing, mergeElements == 0, glass group / backdrop / SDF group layers: bounds = union U of the shape
  rects and position = U.origin; content group: per view a face layer (bounds (0,0,w,h), position as the element) and an
  unclipped content portal (bounds (0,0,W,H)) - the probe's container views have no contentView (a single view's
  content portal sits in a clip layer).  The order of the elements (and of the face/portal pairs, always the same order)
  varies between otherwise identical items (hash order), so the comparison canonicalises it (canon()).
"""
import copy


def corner(w, h, r):
    """-> (layer cornerRadius, cornerCurve) for an NSGlassEffectView of size w x h and cornerRadius r."""
    if r == 0:
        return 0.0, 'circular'                                  # Path.Storage .rect (0x22e0b31a4)
    w, h, r = float(w), float(h), float(r)
    m = h if h < w else w                                       # fcmp d0(h), d12(w); fcsel d0, d0, d12, mi
    m = m * 0.5
    return (m if m < r else r), 'continuous'                   # fcmp d0, d13; fcsel d0, d0, d13, mi


def _walk(t, f):
    f(t)
    for s in t.get('sublayers', []) or []:
        _walk(s, f)


def find_sdf(t):
    if t['class'] == 'SwiftUI.SDFLayer':
        return t
    for s in t.get('sublayers', []) or []:
        r = find_sdf(s)
        if r:
            return r
    return None


def container_tree(tree, views, size, spacing, scale, *, tags=None):
    """Single-view tree (layers.layer_tree built for views[0]) -> container tree (see module docstring)."""
    W, H = size
    t = copy.deepcopy(tree)
    rects = [(float(x), float(H - y - h), float(w), float(h), r) for x, y, w, h, r in views]
    tags = list(tags) if tags is not None else [1 << i for i in range(len(rects))]
    ux = min(r[0] for r in rects); uy = min(r[1] for r in rects)
    U = [ux, uy, max(r[0] + r[2] for r in rects) - ux, max(r[1] + r[3] for r in rects) - uy]
    t['bounds'] = [0, 0, W, H]
    content, glass = t['sublayers'][0], t['sublayers'][1]
    face0, clip0 = content['sublayers'][0], content['sublayers'][1]
    portal0 = clip0['sublayers'][0]
    subs = []
    for x, y, w, h, r in rects:
        f = copy.deepcopy(face0)
        f['bounds'] = [0, 0, w, h]; f['position'] = [x, y]
        rad, curve = corner(w, h, r)
        f['cornerRadius'] = rad; f['cornerCurve'] = curve; f['kvc.continuousCorners'] = int(curve == 'continuous')
        p = copy.deepcopy(portal0)
        p['bounds'] = [0, 0, W, H]; p['position'] = [0, 0]
        subs += [f, p]
    content['sublayers'] = subs
    glass['bounds'] = list(U); glass['position'] = [ux, uy]
    if glass['class'] == 'CASDFLayer':
        glass.setdefault('props',{})['smoothness'] = spacing
    def reshape(g):
        children = g.get('sublayers') or []
        if children and all(c['class'] == 'CASDFElementLayer' for c in children):
            # Every shape host is updated, including the separately filtered
            # shape hosts used by tint gradients. The host retains zero bounds.
            el0 = children[0]
            els = []
            for (x, y, w, h, r), tag in zip(rects, tags, strict=True):
                e = copy.deepcopy(el0)
                e['_shapeTag'] = tag
                if g.get('_shapeFilter') is not None:
                    mask,value = g['_shapeFilter']
                    e['hidden'] = bool((tag ^ value) & mask)
                e['bounds'] = [0, 0, w, h]; e['position'] = [x, y]
                rad, curve = corner(w, h, r)
                e['cornerRadius'] = rad; e['cornerCurve'] = curve; e['kvc.continuousCorners'] = int(curve == 'continuous')
                els.append(e)
            g['sublayers'] = els
            return
        if g['class'].endswith('SDFPortalLayer') and not g.get('props', {}).get('hidesSourceLayer'):
            return                                            # element portal, zero bounds
        g['bounds'] = list(U); g['position'] = [ux, uy]
        if g['class'] == 'CASDFLayer':
            g.setdefault('props', {})['smoothness'] = spacing
        for child in children:
            reshape(child)
        if g.get('mask') is not None:
            reshape(g['mask'])
    for g in glass['sublayers']:
        reshape(g)
    return t


def _key(l):
    return (tuple(l.get('position') or ()), tuple(l.get('bounds') or ()))


def canon(tree):
    """Order-insensitive form of a (container) tree: face/portal pairs of the content group and the elements of the
    backdrop SDF layer sorted by (position, bounds).  A single view is unchanged."""
    sdf = find_sdf(tree)
    if sdf is None:
        return tree
    t = copy.deepcopy(tree)
    sdf = find_sdf(t)
    subs = sdf.get('sublayers') or []
    if subs:
        content = subs[0]
        cs = content.get('sublayers') or []
        if len(cs) > 2 and all(cs[k]['class'] == 'CALayer' for k in range(0, len(cs), 2)):
            pairs = [cs[k:k + 2] for k in range(0, len(cs), 2)]
            pairs.sort(key=lambda p: _key(p[0]))
            content['sublayers'] = [l for p in pairs for l in p]

    def fix(l):
        if l['class'] == 'CASDFLayer':
            for h in l.get('sublayers') or []:
                es = h.get('sublayers') or []
                if len(es) > 1 and all(e['class'] == 'CASDFElementLayer' for e in es):
                    h['sublayers'] = sorted(es, key=_key)
    _walk(sdf, fix)
    return t
