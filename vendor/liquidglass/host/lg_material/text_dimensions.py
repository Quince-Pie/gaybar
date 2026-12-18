"""DesignLibrary TextDimensions from resolved font properties, 0x24094cef4.

Font-axis extraction0x2409996cc retains wght/wdth/HGHT. Text dimensions use
wght's current value, HGHT's current/min/max, then the resolved CT font size.
Font selection and resource loading are separate upstream producers.
"""
from dataclasses import dataclass
import math


@dataclass(frozen=True, slots=True)
class Axis:
    current: float
    default: float
    minimum: float
    maximum: float


# /System/Library/Fonts/SFNS.ttf, macOS26.6.1 25G76. Literal fvar metadata,
# source SHA256 2bfd40dc72e6759e248f82a52a40d551338979fffc9b5c070e685b4b7ad19e66.
# Primary fvar bytes and native font linkage are retained under finish/material/fonts.
SYSTEM_WEIGHT_AXIS=Axis(400.0,400.0,1.0,1000.0)


def _signed_distance(value, origin):
    difference=value-origin
    magnitude=math.sqrt(difference*difference)
    return -magnitude if value<origin else magnitude


def _unit(value):
    value=value if value>=0.0 else 0.0  # unordered goes to positive zero
    return 1.0 if value>1.0 else value


def from_resolved_font(point_size, *, weight_axis=None, height_axis=None, ct_weight=0.0):
    """Exact arithmetic after the native font/axis lookup boundary.

    Axis records are (current,default,min,max). The height range's native BRK
    precondition is represented as ValueError before returning a result.
    """
    if weight_axis is None:
        weight=_unit(_signed_distance(float(ct_weight),-1.0)*.5)
    else:
        weight=_unit(_signed_distance(float(weight_axis.current),110.0)/750.0)
    height=0.0
    if height_axis is not None:
        lo,hi=float(height_axis.minimum),float(height_axis.maximum)
        if not lo<=hi:raise ValueError('font HGHT axis range violates native precondition')
        width=math.sqrt((hi-lo)*(hi-lo))
        if width>2.0**-26:
            height=_unit(_signed_distance(float(height_axis.current),lo)/width)
    return weight,height,float(point_size)


def system_default():
    """Target Mac's default system metrics, using the extracted numeric producer.

    CoreText SetDescriptorInfoForUIType case2 enters UIFontNameForUIType then
    stores the literal13.0 at0x183431794..798; a zero requested size chooses it.
    SFNS fvar contains wght default400 and no HGHT axis.
    """
    return from_resolved_font(13.0,weight_axis=SYSTEM_WEIGHT_AXIS)
