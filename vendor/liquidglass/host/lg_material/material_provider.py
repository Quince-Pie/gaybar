"""Stateful extracted material provider: configuration + luminance events + time.

The caller delivers SDFLayer observer luminance events after lg_luma's callback
conversion and uses the same graph timestamp for target updates and frame samples.
No captured weights, adapted scheme, recipe or layer parameters are accepted.
Instances own their history and are updated serially, as on SwiftUI's update queue.
"""

from dataclasses import dataclass, field
import copy

from . import material_model as M
from .animator import MaterialAnimation
from .fluid import CompositeValue
from .resolved_value import ResolvedValue, TintValue
from .matrix_vector import MatrixValue
from .material_state import MaterialState
from .resolve import resolve_composite
from . import specs

_UNCHANGED = object()
_IDENTITY_FIELDS = ('kind', 'u40', 'vbyte', 'b0e', 'u64_10', 'flags', 'b20', 'b21', 'b22', 'layers')


@dataclass(slots=True)
class MaterialProvider:
    state: MaterialState = field(default_factory=MaterialState)
    animation: MaterialAnimation = field(default_factory=MaterialAnimation)
    foreground_animation: MaterialAnimation = field(default_factory=MaterialAnimation)
    measurement: float | None = None
    inputs: dict | None = None
    configurations: dict = field(default_factory=dict)
    cfg: dict | None = None
    environment: dict | None = None
    material_value: ResolvedValue | None = None
    foreground_value: MatrixValue | None = None

    def update(self, inputs, now, *, measurement=_UNCHANGED, animate=None, disables_animations=False):
        inputs = copy.deepcopy(inputs)
        if 'colorScheme' in inputs or 'luminance' in inputs:
            raise ValueError('stateful provider takes luminance events; adapted state is internal')
        if measurement is not _UNCHANGED:
            self.measurement = measurement
        self.inputs = inputs
        self.cfg, self.environment, _, _ = M.build(inputs)
        appearance = self.environment['colorScheme']
        decision = self.state.update(appearance=appearance, environment_flags=self.cfg['flags'],
                                     options=self.cfg['u64_10'], measurement=self.measurement,
                                     base=M.config_base(inputs), subvariant=self.cfg['vbyte'],
                                     disables_animations=disables_animations)
        scheme = appearance if decision.color_scheme is None else decision.color_scheme
        luminance = (0.0 if appearance else 1.0) if decision.luminance is None else decision.luminance
        identity = tuple(self.cfg[name] for name in _IDENTITY_FIELDS)
        self.configurations[identity] = copy.deepcopy(self.cfg)
        target = ResolvedValue(self._make_composite(identity, scheme, luminance),
                               tuple(float(x) * 128.0 for x in inputs.get('focusOffset', (0.0,0.0))),
                               self._make_tints(M.resolved_tints(inputs)))
        animate = decision.install_default_animation if animate is None else bool(animate)
        self.animation.set_target(target, float(now), animate=animate,
                                  frame_interval=decision.frame_interval)
        from . import layers
        foreground = dict(layers.FOREGROUND_DEFAULT[scheme])
        foreground['color'] = (*foreground['color'][:3], layers.INTERACTION_ALPHA[inputs.get('interaction') or 0])
        foreground['tintKind'] = 0x26 if M.config_base(inputs) == 'controlCenter' else 0x25
        self.foreground_animation.set_target(MatrixValue(tuple(layers.face_vcm(foreground))), float(now),
                                              animate=decision.animate_content)
        if self.material_value is None:
            self.material_value = self.animation.target
        if self.foreground_value is None:
            self.foreground_value = self.foreground_animation.target
        return decision

    def _make_composite(self, identity, scheme, luminance):
        return CompositeValue({(identity, scheme): 1.0}, luminance)

    def _make_tints(self, tints):
        return TintValue.encode(tints)

    def sample_material(self, now, *, finish_early=False):
        """Advance the material owner at its caller's graph timestamp."""
        self.material_value = self.animation.sample(float(now),finish_early=finish_early)
        return self.material_value

    def sample_foreground(self, now, *, finish_early=False):
        """Advance the independent shape-style owner at its graph timestamp."""
        self.foreground_value = self.foreground_animation.sample(float(now),finish_early=finish_early)
        return self.foreground_value

    def composite(self, now, *, finish_early=False):
        """Convenience frame tick when both owners receive the same timestamp."""
        self.sample_foreground(now,finish_early=finish_early)
        return self.sample_material(now,finish_early=finish_early)

    def recipe(self, now, *, finish_early=False):
        self.composite(now, finish_early=finish_early)
        return self.current_recipe()

    def current_recipe(self):
        """Resolve the last material-owner value without advancing either clock."""
        value = self.material_value
        if value is None:
            raise ValueError('update must establish the material before resolving it')
        keys = [(self.configurations[identity], scheme, weight)
                for (identity, scheme), weight in value.weights.items()]
        sol = self.inputs.get('solarium', {})
        with specs.tuning_scope({'highlightWhite': sol.get('HighlightWhite'), 'textFrost': sol.get('TextFrost'),
                                 'noBlurReducedFrost': bool(sol.get('NoBlurReducedFrost'))}):
            return resolve_composite(keys, value.luminance, self.environment, M.dispatch_fn(None))

    def tree(self, now, *, finish_early=False):
        self.composite(now,finish_early=finish_early)
        return self.current_tree()

    def current_tree(self):
        """Build the frame from the last values of both independent owners."""
        if self.inputs is not None and M.config_base(self.inputs) == 'identity' and not self.inputs.get('interaction'):
            # AppKit184e1d390..1d954 omits the material subtree for idle identity.
            # Transition-time owner teardown/recreation is a separate graph policy.
            return {'class': 'NSViewBackingLayer', 'name': None, 'sublayers': []}
        recipe = self.current_recipe()
        value = self.material_value
        from . import layers
        scheme = self.environment['colorScheme'] if self.state.adapted_color_scheme is None else self.state.adapted_color_scheme
        foreground = dict(layers.FOREGROUND_DEFAULT[scheme])
        rgb = foreground['color'][:3]
        foreground['color'] = (*rgb, layers.INTERACTION_ALPHA[self.inputs.get('interaction') or 0])
        foreground['tintKind'] = 0x26 if M.config_base(self.inputs) == 'controlCenter' else 0x25
        tints = value.tints.decode() if self.animation.value_was_transformed else M.resolved_tints(self.inputs)
        tree = M.tree_from_recipe(self.inputs, recipe, self.cfg, self.environment, foreground=foreground,
                                  tints=tints, focus_offset=tuple(x / 128.0 for x in value.focus))
        face_matrix = self.foreground_value.values
        for layer in (tree.get('sublayers') or [{}])[0].get('sublayers',[]):
            for filter in layer.get('filters',[]):
                if filter['type'] == 'vibrantColorMatrix':
                    filter['inputs']['inputColorMatrix']['matrix'] = tuple(face_matrix)
        return tree

    def render_inputs(self, now, *, finish_early=False):
        from .material_adapter import render_inputs
        return render_inputs(self.inputs, tree=self.tree(now, finish_early=finish_early))
