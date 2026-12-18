"""Whole material animation vector, including focus and tagged HDR tint colors.

DesignLibrary Resolved.AnimatableData 0x24097c55c..8d4 and ResolvedTint's
map operations 0x24092a210 / 0x24092c480 / 0x24092c9c4 / 0x24097f4f8.
Color.ResolvedHDR._Animatable is five floats but only its first four are
arithmetic coordinates: headroom is combined by max, excluded from the norm,
and preserved by scaling (SwiftUICore 0x22df38ae4..c30).
"""

from dataclasses import dataclass, field
from .color_animation import hdr_encode, hdr_decode
from .fluid import CompositeValue
from .pstruct import F


@dataclass(frozen=True, slots=True)
class ColorVector:
    values: tuple = (0.0, 0.0, 0.0, 0.0, 0.0)

    def scaled(self, factor):
        factor = F(factor)
        return ColorVector(tuple(F(v * factor) for v in self.values[:4]) + self.values[4:])

    def combined(self, other, subtract=False):
        a, b = self.values, other.values
        rgba = tuple(F(x-y if subtract else x+y) for x,y in zip(a[:4],b[:4],strict=True))
        return ColorVector(rgba + (b[4] if a[4] <= b[4] else a[4],))

    def magnitude_squared(self):
        a,b,c,d = (float(F(x*x)) for x in self.values[:4])
        return ((c+d)+b)+a


@dataclass(slots=True)
class TintValue:
    colors: dict = field(default_factory=dict)

    @classmethod
    def encode(cls, tints):
        # 0x24092e38c iterates the original array and assigns by the UInt tag;
        # duplicate tags retain the last element. Zero colors are not pruned.
        return cls({t['tags']: ColorVector(hdr_encode(t['color'], t.get('headroom', float('nan')))) for t in tints})

    def decode(self):
        # 0x240929ee4 gathers the keys, sorts UInt ascending (0x24092b87c),
        # and decodes every value, including zero-alpha values.
        out = []
        for tag, value in sorted(self.colors.items()):
            rgba, headroom = hdr_decode(value.values)
            out.append({'tags': tag, 'color': rgba, 'headroom': headroom})
        return out

    def scaled(self, factor):
        return TintValue({key: value.scaled(factor) for key,value in self.colors.items()})

    def added(self, other):
        colors = dict(self.colors)
        for key,value in other.colors.items():
            colors[key] = colors[key].combined(value) if key in colors else value
        return TintValue(colors)

    def subtracted(self, other):
        colors = dict(self.colors)
        for key,value in other.colors.items():
            colors[key] = colors.get(key, ColorVector()).combined(value, subtract=True)
        return TintValue(colors)

    def magnitude_squared(self):
        value = 0.0
        for color in self.colors.values():
            value = value + color.magnitude_squared()
        return value


@dataclass(slots=True)
class ResolvedValue:
    composite: CompositeValue = field(default_factory=CompositeValue)
    focus: tuple = (0.0, 0.0)
    tints: TintValue = field(default_factory=TintValue)

    def empty(self):
        composite=self.composite.empty() if hasattr(self.composite,'empty') else CompositeValue()
        tints=self.tints.empty() if hasattr(self.tints,'empty') else TintValue()
        return ResolvedValue(composite,(0.0,0.0),tints)

    @property
    def weights(self):
        return self.composite.weights

    @property
    def luminance(self):
        return self.composite.luminance

    def scaled(self, factor):
        return ResolvedValue(self.composite.scaled(factor), tuple(x*factor for x in self.focus), self.tints.scaled(factor))

    def added(self, other):
        return ResolvedValue(self.composite.added(other.composite),
                             tuple(a+b for a,b in zip(self.focus,other.focus,strict=True)), self.tints.added(other.tints))

    def subtracted(self, other):
        return ResolvedValue(self.composite.subtracted(other.composite),
                             tuple(a-b for a,b in zip(self.focus,other.focus,strict=True)), self.tints.subtracted(other.tints))

    def magnitude_squared(self):
        x,y = self.focus
        return (self.composite.magnitude_squared() + (x*x+y*y)) + self.tints.magnitude_squared()
