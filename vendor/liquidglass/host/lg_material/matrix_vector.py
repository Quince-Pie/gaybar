"""SwiftUI _ColorMatrix animation arithmetic (0x22e49d808..990).

The matrix case of _ShapeStyle_Pack.Fill.AnimatableData delegates to these
twenty-float operations. Each row norm and the row sum round in float32;
the final result is widened to double. No 128 color-space scaling is applied.
"""

from dataclasses import dataclass
from .pstruct import F


@dataclass(frozen=True, slots=True)
class MatrixValue:
    values: tuple = (0.0,) * 20

    def scaled(self, factor):
        factor = F(factor)
        return MatrixValue(tuple(F(v * factor) for v in self.values))

    def added(self, other):
        return MatrixValue(tuple(F(a+b) for a,b in zip(self.values,other.values,strict=True)))

    def subtracted(self, other):
        return MatrixValue(tuple(F(a-b) for a,b in zip(self.values,other.values,strict=True)))

    def magnitude_squared(self):
        rows = []
        for offset in range(0,20,5):
            values = self.values[offset:offset+5]
            result = F(values[0]*values[0])
            for value in values[1:]:
                result = F(result + F(value*value))
            rows.append(result)
        return float(F(F(F(rows[0]+rows[1])+rows[2])+rows[3]))
