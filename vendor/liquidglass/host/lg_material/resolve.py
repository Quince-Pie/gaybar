"""ResolvedRecipe computation, DesignLibrary sub_240981b4c (called from the environment builder sub_2409801bc, itself
called by the layer builder sub_240922488 at 0x240923628).

Inputs: the ResolvedComposite (dictionary ResolvedComposite.Key{ResolvedConfiguration cfg, ColorScheme} -> weight,
plus a Float luminance) and the DesignLibrary Environment built by sub_2409801bc.

Single-key composites with weight 1.0 take the recipe directly (0x2409829cc).
Multi-key composites use composite.py's transcribed animatable representation.
Iteration order is part of the input: Swift Dictionary supplies that order to the
original, and floating-point accumulation must preserve it.
"""
import copy
from .evalspec import dims_D


def recipe_flags(D, cfg):
    """Recipe option flags passed to the dispatch (x1): the layer builder passes 0xe (0x240923618), sub_240981b4c
    clears bit 3 (local_24c8 = param & ~8) and sets it again when D <= 64 from cfg.flags bit 16 (0x240982a0c:
    (cfg.flags >> 13) & 8)."""
    f = 0xe & ~8
    if D <= 64.0:
        f |= (cfg['flags'] >> 13) & 8
    return f


def resolve_single(cfg, color_scheme, luminance, env, dispatch):
    """sub_240981b4c for a single composite key with weight 1.0. Returns the ResolvedRecipe dict:
    {'params', 'layers', 'flags', 'colorScheme', 'optimizationLevel', 'contentEffect'}."""
    D = dims_D(env)                                                  # mdla ?? md ?? 48 (0x240981e80..)
    e = copy.deepcopy(env)
    e['colorScheme'] = color_scheme                                  # key's scheme copied into env field 0x14
    e['luminance'] = luminance                                       # composite luminance, non-nil (0x2409829a0)
    flags = recipe_flags(D, cfg)
    P = dispatch(cfg, flags, e)                                      # sub_2409423e8 @0x240982a44
    P = copy.deepcopy(P)
    r = P['refraction']                                              # 0x240982cd8..0x240982d88
    ia = 0.0 if r is None else r['innerAmount']
    ia = min(ia, 0.0) if ia == ia else 0.0                          # fminnm(innerAmount, 0)
    if r is None:
        r = {'innerHeight': 0.0, 'innerAmount': 0.0, 'outerHeight': 0.0, 'outerAmount': 0.0,
             'outerDistances': (0.0, 0.0), 'outerOpacity': 0.0}
    r = dict(r); r['innerAmount'] = ia
    zero = (r['innerHeight'] == 0 and r['innerAmount'] == 0 and r['outerHeight'] == 0 and r['outerAmount'] == 0
            and r['outerDistances'][0] == 0 and r['outerDistances'][1] == 0 and r['outerOpacity'] == 0)
    P['refraction'] = None if zero else r
    fl = cfg['flags']
    if D > 64.0:                                                     # 0x240982dd8..0x240982de8
        fl &= ~0x1000
    opt = cfg['b21']
    opt = 0 if opt == 3 else opt                                     # min over keys, initial 3 -> 0
    return {'params': P, 'layers': cfg['layers'], 'flags': fl,
            'colorScheme': 1 if color_scheme == 1 else 0,            # sign of the weight sum (0x240982dac)
            'optimizationLevel': opt, 'contentEffect': cfg['b22']}


def resolve_composite(keys, luminance, env, dispatch, *, legacy_colors=False):
    """sub_240981b4c for ordered (cfg, color_scheme, double_weight) keys.

    Layers/flags are ORed, optimization is the minimum non-sentinel level,
    contentEffect is the maximum, and ColorScheme is the sign of the signed
    weight sum (dark contributes -weight; a zero tie selects light).
    """
    from . import composite as C
    keys = tuple(keys)
    if len(keys) == 1 and keys[0][2] == 1.0:
        cfg, scheme, _ = keys[0]
        return resolve_single(cfg, scheme, luminance, env, dispatch)
    D = dims_D(env)
    accumulated = C.zero()
    layers = flags = content_effect = 0
    optimization = 3
    signed_weight = 0.0
    for cfg, scheme, weight in keys:
        local_env = copy.deepcopy(env)
        local_env['colorScheme'] = scheme
        local_env['luminance'] = luminance
        params = dispatch(cfg, recipe_flags(D, cfg), local_env)
        accumulated = C.add(accumulated, C.scaled(C.encode(params, legacy=legacy_colors), weight))
        layers |= cfg['layers']
        flags |= cfg['flags']
        signed_weight += -weight if scheme == 1 else weight
        optimization = cfg['b21'] if optimization == 3 else min(optimization, cfg['b21'])
        content_effect = max(content_effect, cfg['b22'])
    params = C.decode(accumulated, legacy=legacy_colors)
    refraction = params['refraction']
    if refraction is not None:
        inner = refraction['innerAmount']
        refraction['innerAmount'] = min(inner, 0.0) if inner == inner else 0.0
        if all((all(x == 0.0 for x in v) if isinstance(v, tuple) else v == 0.0) for v in refraction.values()):
            params['refraction'] = None
    if D > 64.0:
        flags &= ~0x1000
    return {'params': params, 'layers': layers, 'flags': flags,
            'colorScheme': 0 if signed_weight >= 0.0 else 1,
            'optimizationLevel': 0 if optimization == 3 else optimization, 'contentEffect': content_effect}
