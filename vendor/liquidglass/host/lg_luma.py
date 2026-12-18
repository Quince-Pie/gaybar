"""QuartzCore backdrop luminance, macOS 26.6.1 (25G76), arm64e.

The CPU formulas and ordering come from update_backdrop_luma @0x18a904570,
MetalContext::calculate_average_luma @0x18a82a500 and their completion blocks.
GPU reductions live in lg_metal_luma.slang. This module returns plans/state;
the caller owns textures, completion, source-tree transforms and notification transport.
"""

from dataclasses import dataclass
import math
import struct

import numpy as np
from lg_applepowf import powf as apple_powf
from lg_host import _arm_div32, _arm_mul32, _arm_mul64, _arm_nan32, _arm_nan64, _fma64, fma32


def f32(value: float) -> float:
    with np.errstate(all="ignore"):
        return float(np.float32(value))


def _add64(a: float, b: float) -> float:
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    result = a + b
    return math.nan if math.isnan(result) else result


def _add32(a: float, b: float) -> np.float32:
    a, b = np.float32(a), np.float32(b)
    nan = _arm_nan32(a, b)
    if nan is not None:
        return nan
    with np.errstate(all="ignore"):
        result = a + b
    return np.float32(math.nan) if math.isnan(result) else result


def _div64(a: float, b: float) -> float:
    nan = _arm_nan64(a, b)
    if nan is not None:
        return nan
    if (a == 0.0 and b == 0.0) or (math.isinf(a) and math.isinf(b)):
        return math.nan
    with np.errstate(all="ignore"):
        return float(np.float64(a) / np.float64(b))


def _ceil_fp(value: float) -> float:
    """FRINTP returns a floating value and retains infinities/NaNs/signed zero."""
    if not math.isfinite(value) or value == 0.0:
        return value
    return math.copysign(0.0, value) if -1.0 < value < 0.0 else float(math.ceil(value))


def round_away(value: float) -> float:
    """AArch64 FRINTA: nearest integer, ties away; preserve nonfinite and zero."""
    if not math.isfinite(value) or value == 0.0:
        return value
    magnitude = abs(value)
    whole = math.floor(magnitude)
    rounded = whole + (magnitude - whole >= 0.5)
    return math.copysign(float(rounded), value)


def quantize_luma(value: float) -> float:
    """Notification block @0x18a904da4..dbc: f32(frinta(f32(luma*64))/64)."""
    return f32(round_away(f32(f32(value) * 64.0)) * 0.015625)


@dataclass(slots=True, kw_only=True)
class SwiftUILumaState:
    """SwiftUI SDFLayer's final observer boundary, not the material history.

    Init @0x22e277588..594 sets positive qNaN and @0x22e2774ec..4f4 clears
    the observer. Attaching/detaching that observer is owned by the UI runtime.
    The receive operation runs on the client main queue and returns an observer
    notification value; it does not invent a provider event or its timing.
    """
    value: float = math.nan
    observer_present: bool = False

    def change_observer(self, present: bool, *, identity_changed: bool) -> float | None:
        """backdropObserver.didSet @0x22e2773ec: replay cached value on attachment.

        The caller compares actual observer identity and marks its UI layer
        dirty when it changes. Detachment retains the cached value. Attaching
        or replacing a nonnil observer immediately passes it a cached non-NaN;
        an identical observer gets no notification.
        """
        self.observer_present = present
        if identity_changed and present and not math.isnan(self.value):
            return self.value
        return None

    def set_tracking(self, enabled: bool, *, was_tracking: bool) -> None:
        """updateSDFEffects @0x22e27ab80..abd0 clears cache only on true→false.

        was_tracking is read from the actual CABackdropLayer being updated.
        A replacement layer starts false even while the SDFLayer cache survives.
        This sends no observer notification. It therefore does not directly
        reset the downstream provider's last luminance/history. A queued
        delegate callback can still arrive afterward: receive does not test
        the tracking flag, matching Apple's callback.
        """
        if was_tracking and not enabled:
            self.value = math.nan

    def receive(self, delegate_value: float) -> float | None:
        """@0x22e27c75c..7b4: f32, nearest 1/32, store unless equal, then notify.

        Equality keeps the old sign of zero. A changed NaN is stored but does
        not notify; a changed non-NaN notifies only while an observer exists.
        """
        value = f32(round_away(f32(f32(delegate_value) * 32.0)) * 0.03125)
        if self.value == value:
            return None
        self.value = value
        return value if self.observer_present and not math.isnan(value) else None


def edr_inverse_scale(surface_edr: float = 1.0, gamma: float = 2.2) -> float:
    """@0x18a82a884..898: Apple's powf(surface+0x58, float(-1/Context.gamma))."""
    exponent = float(_arm_div32(-1.0, gamma))
    return apple_powf(f32(surface_edr), exponent)


def average_luma(sums: tuple[float, float, float, float], edr_inverse: float | None = None,
                 *, surface_edr: float = 1.0, gamma: float = 2.2) -> float:
    """compute completion @0x18a82b7d8..830; zero/negative alpha returns -1.

    The default derives the inverse from surface_edr and gamma using the
    extracted Apple powf. edr_inverse accepts the already-computed factor when
    modeling the actual asynchronous completion interface; CA computes it before
    submission, not when the callback runs.
    """
    red, green, blue, alpha = map(f32, sums)
    # FCMP/B.LS skips on ordered <= 0; unordered falls through and propagates NaN.
    if alpha <= 0.0:
        return -1.0
    if edr_inverse is None:
        edr_inverse = edr_inverse_scale(surface_edr, gamma)
    weighted = _add64(_fma64(green, 0.7152, _arm_mul64(red, 0.2126)), _arm_mul64(blue, 0.0722))
    return f32(_div64(_arm_mul64(weighted, f32(edr_inverse)), alpha))


def tile_luma(sums: list[tuple[float, float]], edr_inverse: float | None = None,
              *, surface_edr: float = 1.0, gamma: float = 2.2) -> float:
    """Tile completion @0x18a82b634..6f4, exact float accumulation/reduction tree.

    Inputs are ordered (half-weighted luminance, alpha) SIMD-group sums: eight
    records per M1 tile. Native code ignores a final group of fewer than eight
    records. NaN/nonpositive alpha returns -1 without applying the EDR factor.
    The buffer must stay alive until completion; this function consumes values.
    """
    accum = [np.float32(0.0)] * 16
    for start in range(0, len(sums) // 8 * 8, 8):
        for pair in range(8):
            for channel in (0, 1):
                index = 2 * pair + channel
                accum[index] = _add32(sums[start + pair][channel], accum[index])

    def reduce(channel: int) -> np.float32:
        values = [_add32(accum[2 * a + channel], accum[2 * b + channel])
                  for a, b in ((0, 5), (1, 4), (3, 7), (2, 6))]
        return _add32(_add32(values[0], values[1]), _add32(values[2], values[3]))

    alpha = reduce(1)
    # FCMP/B.LE includes unordered, unlike the compute completion's B.LS.
    if not alpha > 0.0:
        return -1.0
    if edr_inverse is None:
        edr_inverse = edr_inverse_scale(surface_edr, gamma)
    return float(_arm_div32(_arm_mul32(edr_inverse, reduce(0)), alpha))


def mip_blit_luma(pixel: bytes, edr_inverse: float | None = None,
                   *, surface_edr: float = 1.0, gamma: float = 2.2) -> float:
    """Mip-blit completion @0x18a82b4b0..544, consuming final1×1 BGRA8 bytes.

    Unlike tile/compute, alpha0 produces -1 BEFORE EDR scaling. The EDR factor
    is derived from the 1×1 readback surface, as the native submission does.
    """
    if len(pixel) != 4:
        raise ValueError("a BGRA8 pixel occupies four bytes")
    if edr_inverse is None:
        edr_inverse = edr_inverse_scale(surface_edr, gamma)
    blue, green, red, alpha = pixel
    if alpha:
        value = _arm_mul32(red, struct.unpack("<f", struct.pack("<I", 0x3E59B3D0))[0])
        value = fma32(green, struct.unpack("<f", struct.pack("<I", 0x3F371759))[0], value)
        value = fma32(blue, struct.unpack("<f", struct.pack("<I", 0x3D93DD98))[0], value)
        value = _arm_div32(value, alpha)
        value = np.float32(1.0) if value > 1.0 else value
    else:
        value = np.float32(-1.0)
    return float(_arm_mul32(edr_inverse, value))


def notification(value: float, *, protected_surface: bool = False) -> tuple[str, float | None] | None:
    """Server gate @0x18a904dd8..df0 and client callback @0x18a90e170..204.

    Return ("luma", quantized) for normal notifications, ("protected", None)
    for protected content, or None for a failed/unusable measurement. A luma
    notification also invokes didSampleProtectedLuma(false); protected content
    invokes only didSampleProtectedLuma(true). Client delivery is asynchronous.
    """
    value = quantize_luma(value)
    if value >= 0.0:
        return "luma", value
    if math.isnan(value) and protected_surface:
        return "protected", None
    return None


@dataclass(frozen=True, slots=True, kw_only=True)
class DispatchPlan:
    origin: tuple[int, int]
    bounds: tuple[int, int]
    level: int
    groups: tuple[int, int, int]
    threads: tuple[int, int, int]
    sum_threads: int
    iterations: int

    @property
    def count(self) -> int:
        return self.groups[0] * self.groups[1]

    def pack(self, trailing: bytes = b"\0\0") -> bytes:
        """20-byte LumaComputeUniforms; final two bytes are not written/read by CA."""
        if len(trailing) != 2:
            raise ValueError("the uninitialized tail occupies two bytes")
        return struct.pack("<4H2IBB", *self.origin, *self.bounds,
                           self.iterations, self.count, 1, self.level) + trailing


def sum_dispatch(count: int, max_threads: int = 1024) -> tuple[int, int]:
    """@0x18a82a630..690: nextpow2(count/min(count,8)), then cap; ceil iterations."""
    if not 1 <= count <= 0xFFFFFFFF or not 1 <= max_threads <= 1024:
        raise ValueError("nonzero uint32 count and 1..1024 thread limit required")
    quotient = count // min(count, 8)
    threads = min(1 << (quotient - 1).bit_length(), max_threads)
    return threads, (count + threads - 1) // threads


def dispatch_plan(rect: tuple[int, int, int, int], level: int = 0,
                  execution_width: int = 32, max_threads: int = 1024) -> DispatchPlan:
    """Compute route @0x18a82a57c..6fc, for a clipped source-local int32 rect.

    Surface mip level is applied to origins/sizes independently, with each size
    clamped to at least one. CA narrows the origin and end to uint16. Host
    allocation/texture limits remain the renderer's responsibility.
    """
    if len(rect) != 4 or any(not -(1 << 31) <= x < (1 << 31) for x in rect):
        raise ValueError("rect must contain four signed 32-bit integers")
    if not 0 <= level <= 31 or execution_width < 1 or not execution_width <= max_threads <= 1024:
        raise ValueError("invalid mip level or threadgroup capabilities")
    x, y, w, h = rect
    width, height = max(1, w >> level), max(1, h >> level)
    tx, ty = execution_width, max_threads // execution_width
    gx = (math.ceil(f32(width) * 0.125) + tx - 1) // tx
    gy = (height + ty - 1) // ty
    count = gx * gy
    st, iterations = sum_dispatch(count, max_threads)
    ox, oy = (x >> level) & 0xFFFF, (y >> level) & 0xFFFF
    end = (math.trunc(f32(f32(ox) + f32(width))) & 0xFFFF,
           math.trunc(f32(f32(oy) + f32(height))) & 0xFFFF)
    return DispatchPlan(origin=(ox, oy), bounds=end, level=level, groups=(gx, gy, 1),
                        threads=(tx, ty, 1), sum_threads=st, iterations=iterations)


def select_source(*, has_variable_blur: bool, allows_filtered: bool,
                  capture: object | None, preserved_capture: object | None = None,
                  pyramid: object | None = None) -> object | None:
    """update_backdrop_luma @0x18a90470c..734: +30 pyramid, +28 saved, +20 capture."""
    if has_variable_blur and pyramid is not None and allows_filtered:
        return pyramid
    return preserved_capture if preserved_capture is not None else capture


def source_sample_level(*, pyramid_n_mips: int | None = None) -> int:
    """The selected source Surface+0x60, read by calculate_average_luma.

    Ordinary capture/preserved surfaces start at level0, including cache reuse
    (@0x18a820ca4). A generated variable-blur pyramid stores its final generated
    mip, actual n_mips−1 (@0x18a81fc18..1c; generic route @0x18a7211f8..1fc).
    n_mips is blur_pyramid_plan's count, after its no_base_mip adjustment.
    Pass that count only when select_source chose the filtered pyramid.
    """
    if pyramid_n_mips is None:
        return 0
    if not 1 <= pyramid_n_mips <= 32:
        raise ValueError("a created pyramid has 1..32 generated mip levels")
    return pyramid_n_mips - 1


@dataclass(frozen=True, slots=True, kw_only=True)
class TileDispatchPlan:
    size: tuple[int,int]
    extent: tuple[int,int]
    groups: tuple[int,int]
    threads: tuple[int,int,int] = (16,16,1)

    @property
    def count(self) -> int:
        return self.groups[0] * self.groups[1] * 8

    def pack(self) -> bytes:
        return struct.pack("<4H",self.size[0]&0xffff,self.size[1]&0xffff,self.groups[0]&0xffff,0)


def tile_dispatch_plan(size: tuple[int,int], extent: tuple[int,int], level: int = 0) -> TileDispatchPlan:
    """0x18a82aa40..ab1c: logical size+0x38; rendered extent+0xf0; encoder32×32.

    extent is the source's tracked render extent, not its allocated texture size
    or logical bounds. The native shader masks against logical size but emits
    records for every tile in the render extent. The measurement subrect is not
    used by this recovery path.
    """
    if not 0 <= level <= 31 or any(not 0 <= v <= 0x7fffffff for v in (*size,*extent)):
        raise ValueError("nonnegative int32 dimensions and level0..31 required")
    logical=tuple(max(1,v>>level) for v in size)
    rendered=tuple(max(1,v>>level) for v in extent)
    return TileDispatchPlan(size=logical,extent=rendered,groups=tuple((v+31)//32 for v in rendered))


def mip_blit_plan(size: tuple[int,int], *, context_edr: float = 1.0) -> dict:
    """0x18a82ac5c..af44: full logical source, regardless of measurement/mip.

    Flags0x16144f include bit18, so create_surface rounds each physical dimension
    to a power of two (@0x18a82075c..7b8); cache reuse requires these exact rounded
    dimensions (@0x18a820b84..ba4). All physical pixels clear transparent, then
    Context::copy_surface draws the logical rectangle with linear/no-mip sampling.
    Metal generates the full chain; the last physical mip is copied into shared
    1×1 BGRA8. Both created surfaces inherit Context+0xed8 because allocation
    flags include bit12 (@0x18a8204d4..4f8). No caller subrect applies.
    """
    if len(size)!=2 or any(not 1<=v<=0x7fffffff for v in size):
        raise ValueError("a created source has positive int32 logical dimensions")
    physical=tuple(1<<(v-1).bit_length() for v in size)
    return dict(size=tuple(size),texture_size=physical,mip_count=max(physical).bit_length(),
                source_level=0,format=80,clear=(0.,0.,0.,0.),
                scissor=(0,0,min(size[0]+1,physical[0]),min(size[1]+1,physical[1])),
                readback_size=(1,1),readback_level=max(physical).bit_length()-1,readback_edr=f32(context_edr))


def mip_copy_uniforms(*, source_edr: float = 1.0, context_edr: float = 1.0,
                      gamma: float = 2.2) -> bytes:
    """Copy-shader numerical inputs, sourced from bind_surface and MetalContext::draw.

    Surface binding stores float(1/source.edr) if its EDR is neither0 nor1
    (@0x18a6629b0..9e0). Draw raises that to float(1/gamma), then narrows to half
    (@0x18a822e88..f18). These are gamma-encoded Surface inputs; bind/unbind image
    state clears its linear-image flag (@0x18a6607d0..7f4).
    The destination's HDR pair comes from maxNum(Context.edr,1e-6f) and its
    reciprocal, each raised to float(1/gamma) (@0x18a822e00..e78).
    BGRA8 noise scale is half(float(2/255)*1), from @0x18a8253b4..3dc.
    The BGRA8 copy has unbounded-range=false and no blend-tail operation.
    """
    source_edr,context_edr = f32(source_edr),f32(context_edr)
    exponent = float(_arm_div32(1.0,gamma))
    source_scale = 1.0
    apply_edr = source_edr != 0.0 and source_edr != 1.0
    if apply_edr:
        source_scale = apple_powf(float(_arm_div32(1.0,source_edr)),exponent)
    apply_hdr = context_edr != 0.0 and context_edr != 1.0
    hdr0=hdr1=1.0
    if apply_hdr:
        minimum=struct.unpack("<f",struct.pack("<I",0x358637BD))[0]
        scale = minimum if math.isnan(context_edr) else max(context_edr,minimum)
        hdr0 = apple_powf(scale,exponent)
        hdr1 = apple_powf(float(_arm_div32(1.0,scale)),exponent)
    # NumPy narrowing retains ARM's half overflow-to-infinity value behavior.
    with np.errstate(all="ignore"):
        factors=np.array([source_scale,struct.unpack("<f",struct.pack("<I",0x3C008081))[0],hdr0,hdr1],"<f2").tobytes()
    return factors+struct.pack("<3I",apply_edr,apply_hdr,0)


def native_submission(*, source: str, size: tuple[int,int], extent: tuple[int,int],
                      output: str, metadata_output: str, pyramid_n_mips: int | None = None,
                      measurement: tuple[int,int,int,int] | None = None, source_flags94: int = 0,
                      source_edr: float = 1.0, context_edr: float = 1.0, gamma: float = 2.2,
                      average_library: str = "luma_average", sum_library: str = "luma_sum",
                      tile_library: str = "luma_tile", copy_pipeline: str = "luma_copy",
                      noise_copy_pipeline: str = "luma_copy_noise", noise_texture: str = "luma_noise",
                      disable_compute: bool = False, disable_tile: bool = False,
                      protection_options: int = 0) -> dict:
    """Build one ordered lg_render luma step with actual encoder-failure recovery.

    Inputs describe the source already chosen by select_source. size is logical
    Surface+0x38, extent is tracked Surface+0xf0, and source_flags94 bit1 requests
    dithering (set for every generated variable-blur pyramid, including one-level
    ones). Pass pyramid_n_mips only for a selected pyramid. The caller supplies
    the corresponding compiled Slang libraries/pipelines and original noise data.
    Debug route disabling mirrors CA_DISABLE_LUMA_COMPUTE/CA_DISABLE_TILE_SHADERS.

    This is for unprotected sources; protected-content notification is selected
    before calculate_average_luma. protection_options models Context+0xf70's
    recovery gate, which is distinct from protection on the selected surface.
    """
    level=source_sample_level(pyramid_n_mips=pyramid_n_mips)
    if level==0 and (extent[0]==0 or extent[1]==0):
        raise ValueError("a selected backdrop source has positive base render extent")
    plan=dispatch_plan(measurement if measurement is not None else (0,0,*size),level)
    tile_dispatch_plan(size,extent,level)  # validate distinct tracked dimensions
    dither=bool(source_flags94 & 2)
    parameters=dict(source=source,size=list(size),extent=list(extent),level=level,
                    compute_uniforms=plan.pack().hex(),groups=list(plan.groups[:2]),threads=list(plan.threads[:2]),
                    sum_threads=plan.sum_threads,average_library=average_library,sum_library=sum_library,
                    tile_library=tile_library,copy_pipeline=noise_copy_pipeline if dither else copy_pipeline,
                    copy_uniforms=mip_copy_uniforms(source_edr=source_edr,context_edr=context_edr,gamma=gamma).hex(),
                    disable_compute=bool(disable_compute),disable_tile=bool(disable_tile),
                    protection_options=protection_options,out=output,metadata_out=metadata_output)
    parameters["completion_inverse_bits"]=struct.pack("<f",edr_inverse_scale(source_edr,gamma)).hex()
    parameters["mip_completion_inverse_bits"]=struct.pack("<f",edr_inverse_scale(context_edr,gamma)).hex()
    if dither:
        parameters["noise_texture"]=noise_texture
    return {"kind":"luma","pass":parameters}


def complete_native_input(raw: bytes, route: str, *, source_edr: float = 1.0,
                          context_edr: float = 1.0, gamma: float = 2.2,
                          edr_inverse: float | None = None) -> float:
    """Consume a completed native step's raw values; apply notification separately.

    Call only when metadata.completion is true. accepted=true alone is not enough:
    the original mip route can returntrue after a blit-encoder creation failure.
    Decode metadata.inverse_bits as a little-endian float and pass edr_inverse
    to preserve the submission snapshot across later EDR changes. Without that
    override, the EDR arguments must belong to the original submission.
    """
    if route == "compute":
        if len(raw)!=16:
            raise ValueError("compute completion requires one float4")
        return average_luma(struct.unpack("<4f",raw),edr_inverse,surface_edr=source_edr,gamma=gamma)
    if route == "tile":
        if len(raw)%8:
            raise ValueError("tile completion requires float2 records")
        return tile_luma(list(struct.iter_unpack("<2f",raw)),edr_inverse,surface_edr=source_edr,gamma=gamma)
    if route == "mip":
        return mip_blit_luma(raw,edr_inverse,surface_edr=context_edr,gamma=gamma)
    raise ValueError(f"unknown completed luma route: {route}")


def standardize_subrect(rect: tuple[float, float, float, float]) -> tuple[float, float, float, float]:
    """CABackdropLayer commit @0x18a625374..3d4 standardizes negative sizes."""
    x, y, w, h = rect
    if w < 0.0:
        x, w = x + w, -w
    if h < 0.0:
        y, h = y + h, -h
    return x, y, w, h


def measurement_rect(mapped_subrect: tuple[float, float, float, float] | None,
                     surface_bounds: tuple[int, int, int, int], *, capture_scale: float,
                     renderer_scale: float = 1.0, interior: bool = True,
                     raster_offset: float = 0.498046875) -> tuple[int, int, int, int]:
    """update_backdrop_luma @0x18a904808..a14, after geometry mapping.

    mapped_subrect is the result of BackdropGroup::subrect_to_master followed
    by the BackdropBuffer transform (and optional mesh transform). None means
    the committed lumaSubrect has no positive area: measure the full surface.
    Return source-local bounds before dispatch_plan applies its mip level.
    interior is BackdropBuffer+0xe0 bit4. Ordinary glass sets it.
    """
    ox, oy, sw, sh = surface_bounds
    if mapped_subrect is None:
        return 0, 0, sw, sh
    x, y, w, h = mapped_subrect
    if renderer_scale != 1.0 and not interior:
        inverse = 1.0 / renderer_scale
        x0, y0 = math.floor(x * inverse), math.floor(y * inverse)
        x1, y1 = math.ceil((x * inverse) + w * inverse), math.ceil((y * inverse) + h * inverse)
        x, y = x0 * renderer_scale, y0 * renderer_scale
        w, h = (x1 - x0) * renderer_scale, (y1 - y0) * renderer_scale
    if interior:
        x0, y0, x1, y1 = math.ceil(x), math.ceil(y), math.floor(x + w), math.floor(y + h)
    else:
        def raster(v: float) -> int:
            return math.floor(f32(f32(v) + f32(raster_offset)))
        x0, y0, x1, y1 = raster(x), raster(y), raster(x + w), raster(y + h)
    s = f32(capture_scale)
    # CA represents the rounded rect as origin/size before multiplying each.
    sx, sy = x0 * s, y0 * s
    width, height = (x1 - x0) * s, (y1 - y0) * s
    x0, y0 = math.floor(sx) - ox, math.floor(sy) - oy
    x1, y1 = math.ceil(sx + width) - ox, math.ceil(sy + height) - oy
    if x1 <= x0 or y1 <= y0:
        # Its first operand already empty: intersect returns without changing it.
        return x0, y0, x1 - x0, y1 - y0
    left, top = max(x0, 0), max(y0, 0)
    right, bottom = min(x1, sw), min(y1, sh)
    if right <= left or bottom <= top:
        # BoundsImpl::intersect @0x18a648ad0 clears sizes, retaining input origin.
        return x0, y0, 0, 0
    return left, top, right - left, bottom - top


def decode_notification_message(message: bytes) -> tuple[int, float]:
    """Client MIG request @0x18a97065c..674; input may include a Mach trailer.

    ID 40409 is selected by the enclosing MIG dispatcher. This routine checks
    the same simple-message flag and 44-byte size as _XBackdropDidChangeLuma;
    failure there is MIG_BAD_ARGUMENTS (-304). No message is sent by this API.
    """
    if len(message) < 44:
        raise ValueError("truncated BackdropDidChangeLuma message")
    flags, size = struct.unpack_from("<II", message)
    if flags & 0x80000000 or size != 44:
        raise ValueError("MIG_BAD_ARGUMENTS (-304)")
    return struct.unpack_from("<Qf", message, 32)


def next_sample_time(previous: float, rate: float) -> float:
    """@0x18a90475c..784; next quarter-second, always strictly after previous.

    The 0.04 constant belongs inside the fused fallback expression. The rate
    is a duration (default .25 seconds), despite the API name lumaUpdateRate.
    """
    target = round_away(_arm_mul64(_add64(previous, rate), 4.0)) * 0.25
    biased = _fma64(previous, 4.0, 0.04)
    fallback = _ceil_fp(biased) * 0.25
    return target if target > previous else fallback


@dataclass(slots=True, kw_only=True)
class LumaState:
    """BackdropState +0x70 next_time, +0x78 sampled generation, +0xa8 dirty.

    One state belongs to one layer/renderer context. Calls must be serialized
    with capture invalidation, as Apple's locks serialize the corresponding
    state. Scheduling advances before GPU allocation/dispatch and is not rolled
    back after allocation failure or the per-update ten-measurement limit.
    """
    next_time: float = 0.0
    sampled_generation: int = 0
    dirty: bool = False

    def schedule(self, *, now: float, generation: int, rate: float = 0.25,
                 immediate: bool = False, source_present: bool = True,
                 attempted_in_update: int = 0) -> str:
        """Return unchanged/wait/initialized/no-source/limit/measure in CA order.

        Only call for eligible layers: Render::BackdropLayer.flags & 0x4ff ==
        0x403, matching context/buffer, Context+0x3f1 bit5 clear. updateState
        entry itself is gated on display-update flags upstream.
        """
        generation &= 0xFFFFFFFF
        self.dirty = generation != self.sampled_generation
        if not self.dirty:
            return "unchanged"
        if self.next_time - now > 0.035:
            return "wait"
        if self.next_time == 0.0 and not immediate:
            self.next_time = next_sample_time(now, 0.0)
            return "initialized"
        if not source_present:
            return "no-source"
        self.next_time = next_sample_time(self.next_time, rate)
        self.sampled_generation = generation
        return "limit" if attempted_in_update >= 10 else "measure"
