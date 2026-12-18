#!/usr/bin/env python3
"""flatten.py: turn a gpuprobe2 glass tree into a flat {key: value} dict of the values the material model predicts.
Keys:
  struct                      tuple of (depth, class, name) for the SwiftUI.SDFLayer subtree (portals/backing excluded)
  gb.<input>                  glassBackground filter inputs
  bd.<prop>                   CABackdropLayer properties (+ bd.bounds)
  bdsdf.<prop>, bdsdf.effect.<prop>   the CASDFLayer under the backdrop
  bdel.<prop>                 CASDFElementLayer under it (+cornerRadius/cornerCurve/bounds)
  face.<...>                  face layer (first child of the first SDF group container)
  hl.<...>                    highlight CASDFLayer (name @2) and its filters/effect
  other layers: L<path>.<...>
"""
import json, sys

SKIP_PROPS = {'sourceLayerRenderId', 'sourceContextId', 'sourceLayer'}

def find_sdf(t):
    if t['class'] == 'SwiftUI.SDFLayer': return t
    for s in t.get('sublayers', []):
        r = find_sdf(s)
        if r: return r
    return None

def colorval(v):
    if isinstance(v, dict) and 'color' in v: return tuple(v['color']) + (v['space'],)
    return v

def norm(v):
    if isinstance(v, dict):
        if 'color' in v: return colorval(v)
        if 'matrix' in v: return tuple(v['matrix'])
        return {k: norm(x) for k, x in v.items()}
    if isinstance(v, list): return tuple(norm(x) for x in v)
    return v

def layer_values(t, prefix, out):
    for k in ('bounds', 'cornerRadius', 'cornerCurve', 'masksToBounds', 'opacity', 'allowsGroupOpacity', 'hidden',
              'contentsScale', 'backgroundColor', 'compositingFilter', 'maskedCorners', 'kvc.continuousCorners', 'position', 'zPosition'):
        if k in t: out[prefix + k] = norm(t[k])
    for f in t.get('filters', []) or []:
        fp = prefix + 'filter.' + f['type'] + '.'
        out[fp + 'enabled'] = f['enabled']
        for k, v in f['inputs'].items(): out[fp + k] = norm(v)
    for k, v in (t.get('props') or {}).items():
        if k in SKIP_PROPS: continue
        if isinstance(v, dict) and 'class' in v:
            for k2, v2 in v.items(): out[prefix + k + '.' + k2] = norm(v2)
        else:
            out[prefix + k] = norm(v)

def flatten(tree):
    out = {}
    sdf = find_sdf(tree)
    if sdf is None:
        out['struct'] = ('NO_SDFLAYER',)
        return out
    struct = []
    def walk(t, path, depth):
        struct.append((depth, t['class'].split('.')[-1][:40], t.get('name')))
        cls = t['class']
        key = None
        if cls == 'CABackdropLayer': key = 'bd.'
        elif cls == 'CASDFLayer' and t.get('name') == '@0': key = 'bdsdf.'
        elif cls == 'CASDFElementLayer' and path.startswith('bdsdf'):
            # one element per shape; containers have several (bdel. = first, bdel/<i>. = i-th in the holder)
            j = int(path.rsplit('/', 1)[1])
            key = 'bdel.' if j == 0 else 'bdel/%d.' % j
        elif cls == 'CASDFLayer' and t.get('name') == '@2': key = 'hl.'
        if key is None: key = 'L:' + path + '.'
        layer_values(t, key, out)
        base = key[:-1] if not key.startswith('L:') else path
        for i, s in enumerate(t.get('sublayers', [])):
            walk(s, base + '/' + str(i), depth + 1)
    walk(sdf, 'root', 0)
    out['struct'] = tuple(struct)
    # glassBackground inputs under a short prefix
    for k in list(out):
        if k.startswith('bd.filter.glassBackground.'):
            out['gb.' + k[len('bd.filter.glassBackground.'):]] = out.pop(k)
    return out

if __name__ == '__main__':
    for l in open(sys.argv[1]):
        r = json.loads(l)
        if 'end' in r: continue
        f = flatten(r['tree'])
        print(r['i'], len(f))
        if len(sys.argv) > 2:
            for k in sorted(f): print('   ', k, f[k])
