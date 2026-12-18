"""GlassMaterialProvider.Parameters helpers: zero values and the 'zero -> nil' optional setters of DesignLibrary.

Parameters are dicts in the tools/dlstructs.params() format (None = nil optional). Float32 fields hold Python floats
that are exact float32 values; every float32 operation is rounded with F().
Setters (all transcribed from arm64e, unslid addresses):
  shadow      sub_24093b8e8  nil iff every field == 0 (fcmp; +-0), fills nil
  blur        sub_24093b614  nil iff every field is +-0 (bit tests with 0x7fff... masks)
  edgeBleed   sub_24093b548  nil iff every field is +-0, fills nil, useDarkenBlending false
  highlights  sub_24093b6c4  nil iff hdr, inset and both Specular structs are zero (Angle == 0 for spread/offset)
  lensing     sub_24093ba6c  (not reached with non-nil lensing for regular/clear)
"""
import copy
import numpy as np

F32 = np.float32


def F(x):
    return float(F32(x))


def zero_ycc():
    return {'black': 0.0, 'white': 0.0, 'saturation': 0.0, 'normalFill': None, 'dodgeFill': None, 'burnFill': None}


def zero_shadow():
    return {'offset': (0.0, 0.0), 'amount': 0.0, 'height': 0.0, 'inset': 0.0, 'blurRadius': 0.0, 'shadowRadius': 0.0,
            'ycc': zero_ycc(), 'opacity': 0.0, 'vibrancyContribution': 0.0}


def zero_blur():
    return {'radius': 0.0, 'distances': (0.0,) * 5, 'opacities': (0.0,) * 5, 'opacity': 0.0}


def zero_refraction():
    return {'innerHeight': 0.0, 'innerAmount': 0.0, 'outerHeight': 0.0, 'outerAmount': 0.0, 'outerDistances': (0.0, 0.0),
            'outerOpacity': 0.0}


def zero_edgebleed():
    return {'amount': 0.0, 'height': 0.0, 'blurRadius': 0.0, 'opacity': 0.0, 'distances': (0.0, 0.0), 'ycc': zero_ycc(),
            'useDarkenBlending': 0}


def zero_specular():
    return {'height': 0.0, 'opacity': 0.0, 'spread': 0.0, 'curvature': 0.0, 'amount': 0.0, 'ycc': zero_ycc(), 'offset': 0.0}


def zero_highlights():
    return {'hdr': 0.0, 'inset': 0.0, 'key': zero_specular(), 'fill': zero_specular()}


def zero_face():
    return {'opacity': 0.0, 'ycc': zero_ycc()}


def get(P, name, zero):
    """Optional read with the code's nil default (all-zero struct, fills nil)."""
    v = P[name]
    return copy.deepcopy(v) if v is not None else zero()


def _ycc_zero(y):
    return (y['black'] == 0 and y['white'] == 0 and y['saturation'] == 0 and y['normalFill'] is None
            and y['dodgeFill'] is None and y['burnFill'] is None)


def shadow_is_zero(s):
    return (s['offset'][0] == 0 and s['offset'][1] == 0 and s['amount'] == 0 and s['height'] == 0 and s['inset'] == 0
            and s['blurRadius'] == 0 and s['shadowRadius'] == 0 and _ycc_zero(s['ycc']) and s['opacity'] == 0
            and s['vibrancyContribution'] == 0)


def blur_is_zero(b):
    return (b['radius'] == 0 and all(x == 0 for x in b['distances']) and all(x == 0 for x in b['opacities'])
            and b['opacity'] == 0)


def edgebleed_is_zero(e):
    return (e['amount'] == 0 and e['height'] == 0 and e['blurRadius'] == 0 and e['opacity'] == 0
            and all(x == 0 for x in e['distances']) and _ycc_zero(e['ycc']) and not (e['useDarkenBlending'] & 1))


def _spec_zero(s):
    return (s['height'] == 0 and s['opacity'] == 0 and s['spread'] == 0 and s['curvature'] == 0 and s['amount'] == 0
            and _ycc_zero(s['ycc']) and s['offset'] == 0)


def highlights_is_zero(h):
    return h['hdr'] == 0 and h['inset'] == 0 and _spec_zero(h['key']) and _spec_zero(h['fill'])


def refraction_outer_zero_check(r):
    """inline pattern (e.g. 0x2409165e4..0x240916618): nil iff inner (2 doubles), outerDistances and outerOpacity are 0
    (outerHeight/outerAmount are the ones just cleared)."""
    return (r['innerHeight'] == 0 and r['innerAmount'] == 0 and r['outerDistances'][0] == 0 and r['outerDistances'][1] == 0
            and r['outerOpacity'] == 0)


def set_shadow(P, s):
    P['shadow'] = None if shadow_is_zero(s) else s


def set_blur(P, b):
    P['blur'] = None if blur_is_zero(b) else b


def set_edgebleed(P, e):
    P['edgeBleed'] = None if edgebleed_is_zero(e) else e


def set_highlights(P, h):
    P['highlights'] = None if highlights_is_zero(h) else h
