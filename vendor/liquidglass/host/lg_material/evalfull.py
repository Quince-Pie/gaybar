"""Complete Parameters produced by SpecV1 evaluation sub_240946344 (fields beyond model/evalspec.eval_spec).
Tail stores at 0x2409472dc..0x2409474bc:
  backdropScale = spec value; updateRate = 0 (0x240947300)
  contentOpacity = 0 if cfg+0x10 u64 bit 24 (byte cfg+0x13 bit 0) else 1 (0x2409472ec/0x240947304)
  tinting = {1.0, (-1.0, 0.0, 10.0 if !(cfg.flags & 0x2000000) else 0.0)} non-nil (0x2409472e0, 0x24094740c)
  lensing: non-nil only when cfg+0x22 (ResolvedContentEffect) >= 2 (.lense) (0x240947234..0x240947290): raw 48 bytes
           0xc180000041800000 (16f, -16f), 0x40d33333c0533333 (-3.3f, 6.6f), 0xc0a00000 (-5f, 0), pi/2 (double),
           0 (edgeDistances), 0x3f80000000000000 (0f, 1f); nil when zero (sub_240944700)
  controlContentLensing = nil, controlDisplacement = nil (0x240947470..0x240947490)
  contrastEdge = {hdr 1.0, opacity 0, width 0} (const 0x2409b3430) non-nil
  innerGlow = nil (0x2409474a8)
  radiosity = {height 0, amount 0, saturation 1.0, radius 0} (q1 = 0, const 0x2409a8f60 = (1.0, 0.0)) non-nil
"""
from .evalspec import eval_spec

def eval_full(spec, env, cfg):
    P = eval_spec(spec, env)
    lens = None
    if cfg['b22'] >= 2:
        import struct
        lens = {'raw': (struct.pack('<QQQ', 0xc180000041800000, 0x40d33333c0533333, 0xc0a00000) +
                        struct.pack('<d', 1.5707963267948966) + struct.pack('<QQ', 0, 0x3f80000000000000)).hex()}
    out = {'backdropScale': P['backdropScale'], 'updateRate': 0.0,
           'contentOpacity': 0.0 if (cfg['u64_10'] >> 24) & 1 else 1.0,
           'shadow': P['shadow'], 'blur': P['blur'], 'refraction': P['refraction'], 'faceEffects': P['faceEffects'],
           'edgeBleed': P['edgeBleed'],
           'tinting': {'opacity': 1.0, 'distances': (-1.0, 0.0, 0.0 if cfg['flags'] & 0x2000000 else 10.0)},
           'highlights': P['highlights'], 'sdrAdjustment': P['sdrAdjustment'], 'lensing': lens,
           'controlContentLensing': None, 'controlDisplacement': None,
           'contrastEdge': {'hdr': 1.0, 'opacity': 0.0, 'width': 0.0}, 'innerGlow': None,
           'radiosity': {'height': 0.0, 'amount': 0.0, 'saturation': 1.0, 'radius': 0.0}}
    return out
