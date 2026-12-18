#!/usr/bin/env python3
"""GlassMaterialProvider (DesignLibrary, macOS 26.6.1 25G76) model: NSGlassEffectView inputs -> the values on the
glass layer tree (keys of tools/flatten.py).

Pipeline (each stage is a transcription of the arm64e code; unslid addresses in the module docstrings):
  inputs.py    AppKit Configuration (sub_184e1852c / sub_184e165b4), resolved options (sub_240974e60),
               EnvironmentFlags (sub_2409737f8), Layers (sub_240921b10), ShapeMetrics (SwiftUICore 0x22e5a4b34)
  resolve.py   ResolvedRecipe (sub_240981b4c): recipe flags, dispatch, refraction fix-up, recipe tail
  recipes.py   dispatch (sub_2409423e8) and recipes (regular sub_240965348, clear sub_240951e38, ...)
  specs.py     SpecV1 builders (sub_240963eb8 ... ; clear) - fork B
  evalspec.py / evalfull.py  SpecV1 evaluation (sub_240946344)
  post.py / small.py         post-processing (sub_240915f18 and callees)
  layers.py    ResolvedRecipe -> layer tree values (sub_240922488, sub_240918fa8, sub_24091848c, ...) - fork A

Inputs (dict):
  style 0 regular / 1 clear (NSGlassEffectView.style), variant (AppKit _variant 0..20, overrides style), subvariant
  (AppKit _subvariant: a GlassMaterialProvider.Subvariant.Kind case name, or its index),
  appearance 'light'|'dark', key (window key + app active; the probe's two states), w, h, radius,
  rt / ic / rm (accessibility), lowPower, scale (backing scale), optLevel (NSGlassViewOptimizationLevel or None),
  diffusion (NSGlassDiffusionSetting), subdued / scrim / reducedShadow / clips / lensing / interaction / adaptive
  (NSGlassEffectView private states), luminance (backdrop luminance of an adaptive (small) glass; measured by CA,
  so it is an input), colorScheme (scheme of the ResolvedComposite key of an adaptive glass: hysteresis state, an
  input when known; else derived with hysteresis() from the appearance), solarium (Solarium* defaults, see
  inputs.SOLARIUM_DEFAULTS), container ({'spacing', 'views': [[x, y, w, h, r], ...], 'size': (W, H)} for an
  NSGlassEffectContainerView; w/h/radius are then unused).
Output: predict(inp) -> {flatten key: value}; predict_tree(inp) -> the SDFLayer subtree (jdump format).
"""
import sys, os
HERE = os.path.dirname(os.path.abspath(__file__))
from . import inputs as I
from .resolve import resolve_single
from .evalspec import dims_D
from .text_dimensions import system_default as default_text_dimensions

STYLE_BASE = {0: 'regular', 1: 'clear'}
# Configuration.Base -> ResolvedConfiguration.Base kind for the bases reachable from NSGlassEffectView that the
# model covers (runtime cfg captures, data/v4 + data/sd/sdt_disp): regular 1, clear 3.
RESOLVED_KIND = {'regular': 1, 'clear': 3}


def config_base(inp):
    """GlassMaterialProvider.Configuration.Base name: AppKit _variant (sub_184e165b4, table 0x184d1f020; values > 20
    -> regular) overrides NSGlassEffectView.style (0 regular, 1 clear)."""
    v = inp.get('variant')
    if v is not None:
        return I.APPKIT_VARIANT[v] if 0 <= v <= 20 else 'regular'
    return STYLE_BASE[inp.get('style', 0)]


def build(inp):
    """-> (cfg, env, colorScheme, luminance) for the dispatch."""
    base = config_base(inp)
    dark = inp.get('appearance', 'light') == 'dark'
    key = bool(inp.get('key', True))
    ic = bool(inp.get('ic', False))
    if inp.get('container'):                              # NSGlassEffectContainerView: one material for all shapes
        md, mdla = I.shape_metrics([(v[2], v[3]) for v in inp['container']['views']])
    else:
        md, mdla = I.shape_metrics([(inp['w'], inp['h'])])
    sub = I.subvariant_index(inp.get('subvariant'))    # AppKit _subvariant string -> Subvariant.Kind (0x24090c314)
    # Resolved.dimensions (GlassMaterialProvider.resolveLayers 0x240977150..0x24097721c): fixed for appIcons
    # (Configuration.Base 0xc000000000000018: 64, constant 0x2409b71e0) and widgets (0xc000000000000020: 164,
    # 0x2409b71f0), else for subvariant homescreenResizeHandle (6: 8.0, 0x2409b6380) / homescreenClose (3: 12.0,
    # 0x2409b7200), else the Material.Context shape metrics
    fixed = {'appIcons': 64.0, 'widgets': 164.0}.get(base) or {6: 8.0, 3: 12.0}.get(sub)
    if fixed:
        md = mdla = fixed
    env = {'pixelLength': 1.0 / inp.get('scale', 2.0), 'colorScheme': 1 if dark else 0,
           'colorSchemeContrast': 1 if ic else 0, 'luminance': None,
           'dimensions': {'md': None if md is None else float(md), 'mdla': None if mdla is None else float(mdla)}, 'idiom': 1,
           'appearsActive': int(inp.get('appActive', key)), 'windowAppearsActive': int(inp.get('windowKey', key)),
           'windowBackgroundIsOpaque': 1, 'glassMaterialForeground': 1,
           'hasTintedElements': int(bool(inp.get('tints')) or inp.get('tint') is not None or inp.get('tintLinear') is not None),
           'rt': int(bool(inp.get('rt', False))), 'rm': int(bool(inp.get('rm', False))),
           'buttonShapes': int(ic),                       # AppKit routes Increase Contrast to button shapes (0x184ddb434)
           'lowPower': int(bool(inp.get('lowPower', False))), 'frost': 0, 'diffusion': int(bool(inp.get('diffusion', False))),
           # Environment builder0x2409765cc..690 resolves Font.default, then
           # sub_24094cef4 maps font axes/size; see model/text_dimensions.py.
           'textDimensions': inp.get('textDimensions') or (default_text_dimensions() if base == 'text' else (0.0, 0.0, None))}
    copt = I.CONFIG_DEFAULT_OPTIONS.get(base, 0)
    copt |= 0x4000 if inp.get('adaptive', 0) in (0, 2) else 0  # Configuration.adaptive(_:) (AppKit 0x184e18e4c..)
    if inp.get('lensing') == 2: copt |= 0x1                     # Options.contentLensing (AppKit 0x184e18ba4)
    if inp.get('reducedShadow'): copt |= 0x800000               # Options.reduceShadowRadius (0x184e18c3c)
    if inp.get('subdued') == 1: copt |= 0x40                    # Options.forceSubdued (0x184e18cc0)
    if inp.get('scrim') == 1: copt |= 0x20                      # Options.forceScrim (0x184e18d44)
    if inp.get('clips'): copt |= 0x10                           # Options.excludeShadow (0x184e18dc4)
    S = dict(I.SOLARIUM_DEFAULTS); S.update(inp.get('solarium', {}))
    interaction = {None: 0, 0: 0, 1: 3, 2: 2}[inp.get('interaction')]   # AppKit table 0x1e6675328 (_interactionState < 3)
    cfg = I.resolve_configuration(base, sub, copt, env, interaction=interaction, opt_level=inp.get('optLevel'), S=S)
    flags = cfg['flags']
    adaptive = dims_D(env) <= 64.0 and (flags & 0x1000)
    # ResolvedComposite.luminance: the measured backdrop luminance (Material.StatefulContext.backdropLuminance, kept
    # by GlassMaterialProvider.updateState 0x240988980..0x240988a78) when the glass tracks it, else
    # (colorScheme == .dark) ? 0 : 1 (GlassMaterialProvider.resolveLayers 0x240976ef8..0x240976f24); the runtime env
    # luminance equals this default for every non-adaptive grid item (2046) and 1576/1583 adaptive ones.
    lum = inp.get('luminance') if adaptive and inp.get('luminance') is not None else (0.0 if dark else 1.0)
    cs = env['colorScheme']
    if adaptive:
        if inp.get('colorScheme') is not None:
            cs = inp['colorScheme']                      # scheme of the composite key (e.g. from a trace)
        else:
            # sub_240989b58 0x240989ec4..0x240989f68: Configuration._adaptiveHysteresisRange (not set by AppKit), else
            # clear (0xc000000000000008) with subvariant 1, 2 or 0x14 -> light/dark ranges [0.7, 0.75] (0x2409b82b0),
            # else HysteresisRange.default
            rng = CLEAR_LOCKSCREEN_HYSTERESIS if (base == 'clear' and sub in (1, 2, 0x14)) else HYSTERESIS
            cs = hysteresis(cs, lum, rng)
    return cfg, env, cs, lum


# HysteresisRange.default (0x24090ee58): light [0.2, 0.5] (0x2409117d0; defaults AdaptiveGlassHysteresisLightRangeArray),
# dark [0.6, 0.9] (0x24091188c; AdaptiveGlassHysteresisDarkRangeArray); used by sub_240989b58 (0x240989f30) when the
# Configuration has no _adaptiveHysteresisRange and is not clear with subvariant 1/2/0x14.
HYSTERESIS = ((0.2, 0.5), (0.6, 0.9))
CLEAR_LOCKSCREEN_HYSTERESIS = ((0.7, 0.75), (0.7, 0.75))    # float32 constants at 0x2409b82b0


def hysteresis(scheme, lum, ranges=HYSTERESIS):
    """HysteresisRange.modifyColorScheme(_:context:) (0x240911e7c), applied once from `scheme`."""
    import numpy as np
    f = lambda x: float(np.float32(x))
    lo, hi = (f(ranges[1][0]), f(ranges[1][1])) if scheme == 1 else (f(ranges[0][0]), f(ranges[0][1]))
    l = f(lum)
    if lo <= l <= hi:
        return scheme
    if l < lo:
        return 1                                         # 0x240911ffc: set ColorScheme (0x28f9fe3b0 = dark)
    if hi < l:
        return 0                                         # 0x240912028: light (0x28f9fe3c0)
    return scheme


def dispatch_fn(spec_fn):
    from . import recipes as R
    spec_fn = spec_fn or R.default_spec_fn
    def dispatch(cfg, flags, env):
        return R.dispatch(cfg, flags, env, spec_fn)
    return dispatch


def predict_recipe(inp, spec_fn=None):
    from . import specs
    cfg, env, cs, lum = build(inp)
    if cfg['kind'] is None:
        raise NotImplementedError('text configuration payload (Configuration.text) not modelled')
    sol = inp.get('solarium', {})
    tuning = {'highlightWhite': sol.get('HighlightWhite'),          # sub_24096eab0
              'textFrost': sol.get('TextFrost'),                   # sub_24096ea10
              'noBlurReducedFrost': bool(sol.get('NoBlurReducedFrost'))}  # sub_24096ec7c
    with specs.tuning_scope(tuning):
        return resolve_single(cfg, cs, lum, env, dispatch_fn(spec_fn)), cfg, env


def predict_tree(inp, spec_fn=None):
    """-> the predicted SwiftUI.SDFLayer subtree (jdump format) of the glass (single view or container)."""
    from . import layers, geometry
    if inp.get('container') is not None and not inp['container'].get('views'):
        return {'class':'NSViewBackingLayer','name':None,'sublayers':[]}
    if config_base(inp) == 'identity' and not inp.get('interaction'):
        # AppKit: _variant == 13 (identity) && _interactionState == 0 branches away from the glass configuration
        # (0x184e1d390..0x184e1d3a4 -> 0x184e1d954); at runtime no GlassMaterialProvider update runs and the hosting
        # view has no SwiftUI.SDFLayer (variant-13 items of data/v4 v4s/v4v: traces without dispatch records, dumps
        # without an SDF layer).  With an interaction state the normal path runs (Configuration.identity).
        return {'class': 'NSViewBackingLayer', 'name': None, 'sublayers': []}
    recipe, cfg, env = predict_recipe(inp, spec_fn)
    return tree_from_recipe(inp, recipe, cfg, env)


def resolved_tints(inp):
    """Resolve declared tint colors, including source-derived system names."""
    from .lg_tintmatrix import resolve_static
    tints = inp.get('tints')
    if tints is None:
        tint, tint_linear = inp.get('tint'), inp.get('tintLinear')
        named = tint_linear is None and isinstance(tint, dict) and 'system' in tint and 'space' not in tint
        tints = [] if tint is None and tint_linear is None else [{'tags': 1, 'tint': tint, 'tintLinear': tint_linear,
            'headroom': inp.get('tintHeadroom', None if named else 1.0)}]
        if tints and inp.get('container'):
            container = inp['container']
            tags = container.get('tags') or [1 << i for i in range(len(container['views']))]
            tints = [{**tints[0], 'tags': tag} for tag in tags]
    result = []
    for entry in tints:
        tint, tint_linear = entry.get('tint'), entry.get('tintLinear', entry.get('color'))
        if tint_linear is not None:
            colour = tuple(float(x) for x in tint_linear)
        elif isinstance(tint, dict) and 'system' in tint and 'space' not in tint:
            from lg_cocoa_color import resolve_system_color
            options = dict(tint.get('resolution', {}))
            # D2409887dc..7e8 passes the incoming StatefulContext environment
            # directly to the tint resolver; adapted material scheme is separate.
            options.setdefault('dark', inp.get('appearance', 'light') == 'dark')
            resolved = resolve_system_color(tint['system'], **options)
            if resolved is None:
                raise ValueError('system tint did not resolve: ' + str(tint['system']))
            colour = resolved[:4]
        elif isinstance(tint, dict):
            colour = resolve_static(tint['space'], tint['components'], tint.get('alpha', 1.0), tint.get('converted'))
        else:
            colour = resolve_static('kCGColorSpaceSRGB', tint[:3], tint[3])
        if len(colour) != 4:
            raise ValueError('tint must resolve to four linear RGBA components')
        headroom = entry.get('headroom')
        result.append({'tags': entry['tags'], 'color': tuple(colour),
                       'headroom': float('nan') if headroom is None else headroom})
    return result


def tree_from_recipe(inp, recipe, cfg, env, *, foreground=None, tints=None, focus_offset=None):
    """Build layers from a resolved static or animated provider recipe."""
    from . import layers, geometry
    if inp.get('container') is not None and not inp['container'].get('views'):
        return {'class':'NSViewBackingLayer','name':None,'sublayers':[]}
    tail = {'layers': recipe['layers'], 'flags': recipe['flags'], 'optimizationLevel': recipe['optimizationLevel'],
            'colorScheme': recipe['colorScheme'], 'contentEffect': recipe['contentEffect']}
    cont = inp.get('container')
    if cont:
        x, y, w, h, r = cont['views'][0]
    else:
        w, h, r = inp['w'], inp['h'], inp.get('radius', 0)
    rad, curve = geometry.corner(w, h, r)                 # SwiftUICore shape -> layer corner (model/geometry.py)
    geom = {'w': w, 'h': h, 'radius': rad, 'cornerCurve': curve, 'scale': inp.get('scale', 2.0),
            # NSGlassEffectView _interactionState (0 idle / 1 / 2): alpha of the face's adaptive foreground colour
            # (AppKit GlassInteractionFill 0x185095c14..dd8)
            'interaction': inp.get('interaction') or 0,
            'faceTintKind': 0x26 if config_base(inp) == 'controlCenter' else 0x25}
    if foreground is not None:
        geom['foreground'] = foreground
    geom['focusOffset'] = tuple(inp.get('focusOffset', (0.0, 0.0))) if focus_offset is None else focus_offset
    geom['elementTag'] = (cont.get('tags') or [1])[0] if cont else 1
    base = config_base(inp)
    tints = resolved_tints(inp) if tints is None else tints
    if tints:
        geom['tints'] = [t['color'] for t in tints]
        geom['tintTags'] = [t['tags'] for t in tints]
        geom['tintRecipe'] = {'tag': 0x24 if base in ('appIcons', 'widgets') else 0x26 if base == 'controlCenter' else 0x23}
    if base == 'text':
        # Resolved.tintRecipe = .text(frost: Configuration.Text.frost, subvariant: Configuration.subvariant)
        # (GlassMaterialProvider.resolveLayers 0x24097711c..0x240977134); AppKit's static text configuration has frost
        # nil (0x24090f704/0x24090f70c)
        geom['tintRecipe'] = {'kind': 'text', 'frost': None, 'subvariant': I.subvariant_index(inp.get('subvariant'))}
    sol = inp.get('solarium', {})
    if sol.get('HighlightWhite') is not None:
        geom['highlightWhite'] = sol['HighlightWhite']              # sub_24096eab0 (v > 0 ? v : 1.2)
    if sol.get('ContourGradient') is not None:
        from .variants_d import contour_gradient_byte
        geom['contourGradient'] = contour_gradient_byte(sol)       # sub_24096e854 (Storage +0x19; default 2)
    if sol.get('TextFrost') is not None:
        geom['textFrost'] = sol['TextFrost']                        # sub_24096ea10
    geom['tintMask'] = bool(sol.get('TintMask'))                    # sub_24096eb4c
    geom['useHDRGainMultiply'] = bool(sol.get('UseHDRGainMultiply')) # sub_24096e604
    geom['disableFocusForegroundEffects'] = bool(sol.get('DisableFocusForegroundEffects'))
    if sol.get('ForceFallback'):
        from .fallback_layer import fallback_layer_tree
        tree = fallback_layer_tree(recipe['params'],tail,cfg,env,geom)
    else:
        tree = layers.layer_tree(recipe['params'], tail, cfg, env, geom)
    if cont and geometry.find_sdf(tree) is not None:
        tree = geometry.container_tree(tree, cont['views'], cont.get('size', (1000, 900)), cont.get('spacing', 0),
                                       inp.get('scale', 2.0), tags=cont.get('tags'))
    return tree


def predict(inp, spec_fn=None):
    """-> dict of flattened layer-tree values (tools/flatten.py keys, container trees canonicalised)."""
    return flatten_dump(predict_tree(inp, spec_fn), inp)


def flatten_dump(tree, inp=None):
    """Dumped (or predicted) tree -> {key: value} in the key space of predict() (tools/flatten.py after
    geometry.canon: container element / face order is hash order at runtime)."""
    from .flatten import flatten
    from . import geometry
    return flatten(geometry.canon(tree))


if __name__ == '__main__':
    import json
    inp = json.loads(sys.argv[1]) if len(sys.argv) > 1 else {'style': 0, 'w': 300, 'h': 200, 'radius': 40}
    r, cfg, env = predict_recipe(inp)
    print(json.dumps({k: (v if k != 'params' else '...') for k, v in r.items()}))
