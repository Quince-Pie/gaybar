"""DesignLibrary adaptive material state, 0x2409875bc / 0x240989b58.

State updates are serialized, as on SwiftUI's update thread. Different instances
are independent. Backdrop measurements are the f32 values delivered by SwiftUI's
SDFLayer observer (after its own 1/32 quantization).
"""

from dataclasses import dataclass
import math

from .pstruct import F

DEFAULT_RANGES = ((F(0.2), F(0.5)), (F(0.6), F(0.9)))
CLEAR_LOCKSCREEN_RANGES = ((F(0.7), F(0.75)),) * 2


def modify_color_scheme(current, luminance, appearance, ranges=DEFAULT_RANGES):
    """0x240911e7c: range is selected by Context.appearance; current is mutable history."""
    lo, hi = map(F, ranges[1 if appearance == 1 else 0])
    value = F(luminance)
    if lo <= value <= hi:
        return current
    if math.isnan(lo):
        raise ArithmeticError('Apple HysteresisRange traps at 0x240912070 for a NaN lower bound')
    if value < lo:
        return 1
    if math.isnan(hi):
        raise ArithmeticError('Apple HysteresisRange traps at 0x240912074 for a NaN upper bound')
    if value >= hi:
        return 0
    return current                                          # unordered luminance


@dataclass(slots=True, kw_only=True)
class StateDecision:
    color_scheme: int | None
    luminance: float | None
    luminance_changed: bool
    scheme_changed: bool
    install_default_animation: bool
    animate_content: bool
    frame_interval: float | None


@dataclass(slots=True, kw_only=True)
class MaterialState:
    adapted_color_scheme: int | None = None
    awaiting_initial_luminance: bool = True
    luminance: float | None = None

    def update(self, *, appearance, environment_flags, options=0, measurement=None,
               size='automatic', forced_scheme=None, luminance_mode='automatic', initial_luminance=math.nan,
               base='regular', subvariant=0, ranges=None, has_animation=False, disables_animations=False):
        """Apply the adaptive part of updateState and return its transaction changes.

        Configuration.Size is independent of shape dimensions: .minimum and
        .automatic allow adaptation; .medium/.maximum disable it; dynamic CGSize
        allows it when its smaller side is <=64. NSGlassEffectView uses .automatic.
        Recipe resolution separately determines whether its backdrop tracks luma.
        """
        permitted = bool(environment_flags & (1 << 16))
        if isinstance(size, (tuple, list)):
            width, height = map(float, size)
            minimum = height if height < width else width
            permitted = permitted and not (minimum > 64.0)     # B.HI, unordered remains permitted
        else:
            permitted = permitted and size not in ('medium', 'maximum')
        if not permitted:
            self.adapted_color_scheme = None
            self.luminance = None
            return StateDecision(color_scheme=None, luminance=None, luminance_changed=False, scheme_changed=False,
                                 install_default_animation=False, animate_content=False, frame_interval=None)

        previous = self.adapted_color_scheme
        old_luminance = self.luminance
        value = None
        if luminance_mode == 'fixed' and not math.isnan(initial_luminance):
            value = F(initial_luminance)
        elif luminance_mode != 'fixed' and measurement is not None and not math.isnan(measurement):
            value = F(measurement)
        elif luminance_mode == 'initial' and self.awaiting_initial_luminance and not math.isnan(initial_luminance):
            value = F(initial_luminance)
        elif options & 0x100000:                              # byte +0x2a bit 4, 0x240989458..664
            value = self.luminance
        if measurement is not None:                          # 0x240988a20..38, independently of NaN
            self.awaiting_initial_luminance = False
        changed = (old_luminance is None) != (value is None) or (value is not None and old_luminance != value)
        self.luminance = value
        current = previous if previous is not None else forced_scheme if forced_scheme is not None else appearance
        if forced_scheme is not None:
            adapted = forced_scheme
        elif value is None:
            adapted = appearance
        else:
            if ranges is None:
                ranges = CLEAR_LOCKSCREEN_RANGES if base == 'clear' and subvariant in (1, 2, 0x14) else DEFAULT_RANGES
            adapted = modify_color_scheme(current, value, appearance, ranges)
        scheme_changed = current != adapted
        self.adapted_color_scheme = adapted
        install = changed and not has_animation and not disables_animations and not (options & 0x400000)
        return StateDecision(color_scheme=adapted, luminance=value, luminance_changed=changed, scheme_changed=scheme_changed,
                             install_default_animation=install, animate_content=install and scheme_changed,
                             frame_interval=(1.0 / 30.0 if install and not scheme_changed else None))
