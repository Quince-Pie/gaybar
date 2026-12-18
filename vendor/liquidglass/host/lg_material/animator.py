"""SwiftUI AnimatorState owner for the material's default FluidSpringAnimation.

Addresses are from macOS 26.6.1 SwiftUICore: init 0x22e34da1c,
update 0x22e2ccc48, combine 0x22e2e34cc. The public time is the graph frame
timestamp, not wall-clock elapsed time measured by this implementation.
"""

from dataclasses import dataclass, field
import math

from .fluid import CompositeValue, FluidSpring


def round_away(value):
    """ARM64 FRINTA for the finite frame timestamps admitted by the graph."""
    return math.copysign(math.floor(abs(value) + 0.5), value)


@dataclass(slots=True, kw_only=True)
class AnimatorState:
    interval: CompositeValue
    start_time: float
    frame_interval: float = 0.0
    next_time: float | None = None
    phase: int = 0
    cached_offset: CompositeValue | None = None
    spring: FluidSpring | None = None
    complete: bool = False
    # SwiftUI's global testing override at 0x294b95320 bypasses startup delays.
    bypass_startup_delay: bool = False

    def __post_init__(self):
        if self.next_time is None:
            self.next_time = self.start_time
        if self.cached_offset is None:
            self.cached_offset = self.interval.empty() if hasattr(self.interval,'empty') else type(self.interval)()
        if self.spring is None:
            zero = self.interval.empty if hasattr(self.interval,'empty') else type(self.interval)
            self.spring = FluidSpring(offset=zero(), velocity=zero(), force=zero())

    def compose(self, target, offset):
        # The two operations cannot be reassociated: native dictionary weights
        # use doubles and luminance uses float at each vector operation.
        return target.added(offset).subtracted(self.interval)

    def update(self, target, now, *, finish_early=False):
        if self.complete:
            return target
        if self.next_time + self.frame_interval * -0.5 >= now:
            return self.compose(target, self.cached_offset)
        if self.phase == 0:
            self.start_time = now
            self.phase = 1
        elif self.phase == 1:
            self.phase = 2
            if not self.bypass_startup_delay:
                self.next_time = now + (self.next_time - self.start_time)
                self.start_time = now
                return self.compose(target, self.cached_offset)
        elif self.phase == 2:
            delay = max(self.frame_interval, 1.0 / 60.0) * 2.0
            if delay < now - self.start_time and not self.bypass_startup_delay:
                self.start_time = now - delay
            self.phase = 3
        offset = self.spring.advance(self.interval, now - self.start_time, finish_early=finish_early)
        if offset is None:
            self.complete = True
            return target
        result = self.compose(target, offset)
        self.cached_offset = offset
        self.next_time = now
        if self.frame_interval > 0.0:
            self.next_time = (round_away(now / self.frame_interval) + 1.0) * self.frame_interval
        return result

    def combine(self, interval, now, *, frame_interval=None):
        """Retarget the default spring, preserving its extracted merge semantics.

        FluidSpring.shouldMerge reads velocity and copies force before evaluating
        the old animation. It then stores that copy with the evaluated offset and
        the new relative time. AnimatorState adds the new transition interval
        only after this call; it does not reset the owner's start time or phase.
        """
        elapsed = now - self.start_time
        velocity, force = self.spring.velocity, self.spring.force
        offset = self.spring.advance(self.interval, elapsed)
        self.spring.velocity, self.spring.force = velocity, force
        self.spring.merge(time=elapsed, offset=self.interval if offset is None else offset)
        self.spring.logically_complete = False
        self.interval = self.interval.added(interval)
        self.next_time = now
        if frame_interval is not None:
            self.frame_interval = min(self.frame_interval, frame_interval)


@dataclass(slots=True)
class MaterialAnimation:
    """Animation attribute target ownership for resolved material composites."""
    target: CompositeValue | None = None
    animator: AnimatorState | None = None
    value_was_transformed: bool = False

    def set_target(self, target, now, *, animate=False, frame_interval=None):
        previous = self.target
        self.target = target
        if previous == target:
            return
        self.value_was_transformed = False
        if previous is None or not animate:
            self.animator = None
            return
        delta = target.subtracted(previous)
        if self.animator is not None and not self.animator.complete:
            self.animator.combine(delta, now, frame_interval=frame_interval)
        else:
            self.animator = AnimatorState(interval=delta, start_time=now, frame_interval=frame_interval or 0.0)

    def sample(self, now, *, finish_early=False):
        if self.target is None:
            raise ValueError('set_target must establish the material before sampling')
        if self.animator is None:
            return self.target
        self.value_was_transformed = True
        value = self.animator.update(self.target, now, finish_early=finish_early)
        if self.animator.complete:
            self.animator = None
        return value
