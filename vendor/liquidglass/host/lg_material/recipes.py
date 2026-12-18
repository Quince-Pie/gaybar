"""Recipe dispatch and the regular recipe (DesignLibrary sub_2409423e8, sub_240965348).

spec_fn(kind_name, cfg, env, flags) -> SpecV1 (model/specs.py by fork B, or a captured spec for validation).
"""
import copy
from .evalfull import eval_full
from .post import post, sdr_neutral
from .small import small_path
from .pstruct import get, zero_highlights, set_highlights


def bcfg(cfg):
    """model/cfg.py dict -> the cfg dict format of model/specs.py (fork B)."""
    return {'kind': cfg['kind'], 'v40': cfg['u40'], 'b0d': cfg['vbyte'], 'b0e': cfg['b0e'], 'flags': cfg['flags'],
            'u20': cfg.get('x20', 0), 'layers': cfg['layers']}


def default_spec_fn(name, cfg, env, flags):
    from . import specs as B
    if name == 'regular':
        return B.spec_regular(bcfg(cfg), env, flags)
    if name == 'regular_alt':
        return B.spec_regular_alt(bcfg(cfg), env, flags)
    if name == 'clear':
        return B.spec_clear(bcfg(cfg), env, flags)
    raise KeyError(name)


def regular_recipe(cfg, env, flags, spec_fn=default_spec_fn):
    """sub_240965348 (x0 = cfg, x1 = env, x2 = flags)."""
    kind, u40, vb = cfg['kind'], cfg['u40'], cfg['vbyte']
    if (flags & 2) and vb == 4:                                                      # 0x2409654d4..0x24096552c
        fn = variant_recipe('sub_24094e140')                                         # camera recipe (fork D)
        if fn is None:
            raise NotImplementedError('sub_24094e140 (vbyte 4)')
        return fn(cfg, env, flags, spec_fn)
    low38 = u40 & 0x3fffffffff
    special = False
    if ((u40 >> 38) & 3) >= 3:                                                       # 0x24096553c
        c1 = 1 if kind >= 3 else 0                                                   # subs x8, x26, #3
        x9 = (u40 + 0x3fffffffff + c1) & 0x3fffffffff                                # adc
        c2 = ((kind - 3) & 0xffffffffffffffff) >= 0x13                                # cmp x8, #0x13
        if x9 >= (0 if c2 else 1):                                                   # sbcs / b.hs 0x240965914
            special = (kind | low38) != 0
            if special and ((kind ^ 1) | low38) == 0:                                # 0x240965928
                if vb == 0x13:                                                       # 0x240965928..0x240965980
                    fn = variant_recipe('sub_24095bbd4')                             # fork D
                    if fn is None:
                        raise NotImplementedError('sub_24095bbd4 (vbyte 0x13)')
                    return fn(cfg, env, flags, spec_fn)
                special = False
    if special:                                                                      # 0x24096598c..0x240965edc
        spec = spec_fn('regular_alt', cfg, env, flags)                               # sub_240962ba0 + edits
        P = eval_full(spec, env, cfg)
        return post(P, cfg, env, flags | 0x1380, small=small_path)                   # no tail (b 0x2409658d4)
    spec = spec_fn('regular', cfg, env, flags)                                       # sub_240963eb8
    P = eval_full(spec, env, cfg)                                                    # sub_240946344
    P = post(P, cfg, env, flags | 0x13e0, small=small_path)                          # sub_240915f18 @0x240965640
    c = cfg['flags']
    if (c & 6) != 2:                                                                 # 0x240965670
        if not (c & 0x800000):
            h = get(P, 'highlights', zero_highlights)
            h['key']['opacity'] = 0.0; h['fill']['opacity'] = 0.0
            set_highlights(P, h)                                                     # sub_24093b6c4
        sdr_neutral(P)
    return P


def clear_recipe(cfg, env, flags, spec_fn=default_spec_fn):
    """sub_240951e38: spec (model/specs.spec_clear, fork B), eval, post with flags | (vbyte == 0 ? 0x1780 : 0x1380)
    (0x2409538c4..0x240953920)."""
    spec = spec_fn('clear', cfg, env, flags)
    P = eval_full(spec, env, cfg)
    return post(P, cfg, env, flags | (0x1780 if cfg['vbyte'] == 0 else 0x1380), small=small_path)


RECIPE_BY_KIND = {1: 'regular', 2: 'regular', 0x13: 'regular', 3: 'clear', 0xe: 'clear', 4: 'sub_240950ab8',
                  5: 'sub_240968160', 6: 'sub_2409590b0', 7: 'sub_240957840', 8: 'sub_24095c7e8', 9: 'sub_240958530',
                  10: 'sub_240953ec0', 11: 'sub_240954498', 12: 'sub_240954624', 13: 'sub_24094e140',
                  15: 'sub_24094fbac', 16: 'sub_24095e078', 17: 'sub_24096dac8', 18: 'sub_240969720',
                  20: 'sub_240968910', 21: 'sub_24094f118/sub_24094f660'}      # jump table 0x24086ee4c


def dispatch(cfg, flags, env, spec_fn=default_spec_fn):
    """sub_2409423e8 (x0 = cfg, x1 = flags, x2 = env)."""
    if (cfg['u64_10'] >> 21) & 1:                                                    # cfg+0x12 bit 5 (0x240942470)
        return variant_recipe('sub_24095ad64')(cfg, env, flags, spec_fn)
    top = (cfg['u40'] >> 38) & 3
    if top == 0:
        fn = variant_recipe('sub_24096aa90')
        if fn is None: raise NotImplementedError('text recipe sub_24096aa90')
        return fn(cfg, env, flags, spec_fn)
    if top == 1:
        fn = variant_recipe('sub_240957f1c')
        if fn is None: raise NotImplementedError('coplanar sidebar recipe sub_240957f1c')
        return fn(cfg, env, flags, spec_fn)
    if top == 2:
        # ResolvedConfiguration.Mix is an owned box containing from/to full
        # configurations and a Double fraction. 0x240942964..a6c evaluates both
        # with the same environment and flags, then blends their Parameters.
        from .blend import parameters
        mix = cfg['mix']
        return parameters(dispatch(mix['from'], flags, env, spec_fn),
                          dispatch(mix['to'], flags, env, spec_fn), mix['fraction'])
    name = RECIPE_BY_KIND.get(cfg['kind'], 'sub_24095ad64')
    if name == 'regular':
        return regular_recipe(cfg, env, flags, spec_fn)
    if name == 'clear':
        return clear_recipe(cfg, env, flags, spec_fn)
    fn = variant_recipe(name.split('/')[0])
    if fn is None:
        raise NotImplementedError('recipe %s (kind %d)' % (name, cfg['kind']))
    return fn(cfg, env, flags, spec_fn)


def variant_recipe(name):
    """Variant recipes live in model/variants_*.py as functions recipe_<addr>(cfg, env, flags, spec_fn) -> Parameters
    (e.g. recipe_240958530 for sub_240958530)."""
    from . import variants_c, variants_d, variants_e, variants_t
    for module in (variants_c, variants_d, variants_e, variants_t):
        fn = getattr(module, 'recipe_' + name.replace('sub_', ''), None)
        if fn is not None:
            return fn
    return None
