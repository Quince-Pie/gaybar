"""SwiftUI FluidSpringAnimation's generic vector integrator, macOS 26.6.1.

This is the fixed-step source algorithm (0x22e2c1e0c), not an analytic spring.
Sources and operation ordering are preserved in evidence/suic_fluid_animate.txt.
"""

from dataclasses import dataclass, field
import math
import struct

from .pstruct import F

WEIGHT_EPSILON = 2.0 ** -26                    # 0x2409831e4
HALF_STEP = float.fromhex('0x1.b4e81b4e81b4fp-10')
STEP = float.fromhex('0x1.b4e81b4e81b4fp-9')
STIFFNESS_CAP = float.fromhex('0x1.5f8ffffffffffp+15')
SETTLING_THRESHOLD = struct.unpack('<d', struct.pack('<Q', 0x3f6d7dbf487fcb92))[0]


@dataclass(slots=True)
class CompositeValue:
    """ResolvedComposite vector operations: ordered key weights and f32 luminance.

    Keys are opaque, immutable semantic configuration identities supplied by the
    provider. Iteration order is retained; all runtime configurations are finite.
    """
    weights: dict = field(default_factory=dict)
    luminance: float = 0.0

    def scaled(self, factor):
        if factor == 0.0:                                      # 0x240981194..1bc
            return CompositeValue()
        values = {key: value * factor for key, value in self.weights.items()}
        return CompositeValue({key: value for key, value in values.items() if not abs(value) < WEIGHT_EPSILON},
                              F(self.luminance * F(factor)))

    def added(self, other):
        values = dict(self.weights)
        for key, value in other.weights.items():
            values[key] = values[key] + value if key in values else value
        return CompositeValue({key: value for key, value in values.items() if not abs(value) < WEIGHT_EPSILON},
                              F(self.luminance + other.luminance))

    def subtracted(self, other):
        values = dict(self.weights)
        for key, value in other.weights.items():
            values[key] = values[key] - value if key in values else -value
        return CompositeValue({key: value for key, value in values.items() if not abs(value) < WEIGHT_EPSILON},
                              F(self.luminance - other.luminance))

    def magnitude_squared(self):
        result = float(F(self.luminance * self.luminance))       # 0x240981380..38c
        for value in self.weights.values():
            result = result + value * value                  # 0x2409813e0..3e4
        return result


@dataclass(slots=True, kw_only=True)
class FluidSpring:
    """Serialized SpringState<ResolvedComposite>, including source step quantization.

    `advance` takes animation-relative frame time. Its optional result is the
    generic CustomAnimation result: None signals completion. `finish_early` is
    the AnimationContext policy input; the numerical settling rules are internal.
    """
    response: float = 0.5
    damping_fraction: float = 1.0
    blend_duration: float = 0.0
    offset: CompositeValue = field(default_factory=CompositeValue)
    velocity: CompositeValue = field(default_factory=CompositeValue)
    force: CompositeValue = field(default_factory=CompositeValue)
    time: float = 0.0
    start_time: float = 0.0
    blend_start: float = 0.0
    blend_interval: float = 0.0
    logically_complete: bool = False

    def effective_response(self, time):
        response = self.response
        if self.blend_duration > 0.0 and self.blend_interval != 0.0:
            u = (time - self.blend_start) / self.blend_duration
            u = min(u, 1.0) if u >= 0.0 else 0.0
            smooth = (u * u) * (3.0 - (u + u))
            response = response + self.blend_interval * (1.0 - smooth)
        return response

    def advance(self, target, time, *, finish_early=False):
        response = self.effective_response(time)
        if response > 0.0:
            frequency = float.fromhex('0x1.921fb54442d18p+2') / response
            stiffness = frequency * frequency
        else:
            stiffness = math.inf
        if stiffness > STIFFNESS_CAP:
            stiffness = STIFFNESS_CAP
        if not response > time - self.start_time:              # 0x22e2c2178..2188
            self.logically_complete = True
        cursor = self.time
        if time - cursor > 1.0:                               # 0x22e2c219c..21b8
            cursor = time + float.fromhex('-0x1.1111111111111p-6')
        damping = -(self.damping_fraction * (math.sqrt(stiffness) + math.sqrt(stiffness)))
        while cursor < time:
            half_velocity = self.force.scaled(HALF_STEP).added(self.velocity)
            self.offset = self.offset.added(half_velocity.scaled(STEP))
            damping_force = half_velocity.scaled(damping)
            restoring_force = target.subtracted(self.offset).scaled(stiffness)
            self.force = damping_force.added(restoring_force)
            self.velocity = self.force.scaled(HALF_STEP).added(half_velocity)
            cursor = cursor + STEP
        self.time = cursor
        residual = target.subtracted(self.offset)
        if finish_early:
            return None
        speed = self.velocity.magnitude_squared()
        force = self.force.magnitude_squared()
        maximum = force if speed <= force else speed          # FCSEL LS at 0x22e2c2644
        if maximum > SETTLING_THRESHOLD:
            return self.offset
        tolerance = target.scaled(0.01).magnitude_squared()
        if tolerance > 0.0 and residual.magnitude_squared() > tolerance:
            return self.offset
        return None

    def merge(self, *, time, previous_response=None, offset=None, velocity=None):
        """Source shouldMerge state stores (0x22e2c2fbc..3144).

        The animation owner supplies the previous animation's evaluated offset
        and optional velocity; an absent velocity retains the stored velocity.
        The force is retained, as in the original copied SpringState.
        """
        if velocity is not None:
            self.velocity = velocity
        if offset is not None:
            self.offset = offset
        self.time = self.start_time = time
        if previous_response is not None and previous_response != self.response:
            self.blend_interval = previous_response - self.response
            self.blend_start = time
