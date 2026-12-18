"""Adapter from extracted provider output to the independent renderer's inputs.

The full tree is retained so callers can process all material groups. Convenience
fields use the original renderer harness names and contain unrounded model values.
No captured parameter dump or variants.json is read.
"""

import copy

from .material_model import predict_tree


def _walk(node):
    yield node
    for child in node.get('sublayers', ()):
        yield from _walk(child)
    if node.get('mask') is not None:
        yield from _walk(node['mask'])


def _matrix(node):
    for filter in node.get('filters', ()):
        if filter['type'] == 'vibrantColorMatrix':
            inputs = filter['inputs']
            matrix = inputs.get('inputColorMatrix')
            return {'m': None if matrix is None else list(matrix['matrix']),
                    'backdropAware': bool(inputs.get('inputBackdropAware')), 'clamp': inputs.get('inputClamp'),
                    'preserveHue': inputs.get('inputClampPreserveHue')}
    return None


def render_inputs(inputs, *, tree=None):
    """Return gb/scale/margin/shape/effects plus every extracted layer descriptor.

    A provided tree can be produced by the stateful provider for this frame.
    Absent convenience fields are None; callers must preserve that absence rather
    than substituting a regular-glass pass for backdrop-less material variants.
    """
    tree = predict_tree(inputs) if tree is None else tree
    nodes = tuple(_walk(tree))
    result = {name: None for name in ('gb', 'scale', 'margin', 'corner', 'smoothness', 'ovalization',
                                     'output', 'kfh', 'vcm_face', 'vcm_highlight')}
    result.update(tree=copy.deepcopy(tree), elements=[], sdf_layers=[], tinted_layers=[], backdrops=[])
    for node in nodes:
        props = node.get('props', {})
        if node['class'] == 'CABackdropLayer':
            result['backdrops'].append(copy.deepcopy(node))
            for filter in node.get('filters', ()):
                if filter['type'] == 'glassBackground' and result['gb'] is None:
                    result['gb'] = copy.deepcopy(filter['inputs'])
                    result['scale'], result['margin'] = props['scale'], props['marginWidth']
                    result['backdrop_properties'] = copy.deepcopy(props)
        if node['class'] == 'CASDFElementLayer':
            result['elements'].append(copy.deepcopy(node))
            if result['corner'] is None:
                result['corner'] = node['cornerRadius']
                result['ovalization'] = props['gradientOvalization']
        if node['class'] == 'CASDFLayer':
            result['sdf_layers'].append(copy.deepcopy(node))
            effect = props.get('effect', {})
            if effect.get('class') == 'CASDFOutputEffect' and result['output'] is None:
                result['output'] = {k: v for k, v in effect.items() if k != 'class'}
                result['smoothness'] = props['smoothness']
            if effect.get('class') == 'CASDFKeyFillHighlightEffect' and result['kfh'] is None:
                result['kfh'] = {k: copy.deepcopy(v) for k, v in effect.items() if k != 'class'}
                result['vcm_highlight'] = _matrix(node)
                result['highlight_opacity'] = node['opacity']
            if effect.get('class') == 'CASDFGradientEffect' and (_matrix(node) or {}).get('backdropAware'):
                tinted = copy.deepcopy(node)
                # Group builder 0x240928438..45c: the dump schema omits these
                # control points, but the independent renderer needs their values.
                tinted['props']['effect']['interpolationPoints'] = [
                    [0.0, 0.0, 1.0, 1.0],
                    [0.6093800067901611, 0.0066300001926720142, 0.47124001383781433, 0.9911500215530396]]
                result['tinted_layers'].append(tinted)
        if node['class'] == 'CALayer' and 'backgroundColor' in node and result['vcm_face'] is None:
            result['vcm_face'] = _matrix(node)
            result['face_opacity'] = node['opacity']
    return result
