"""Compile extracted analytic and merged Liquid Glass materials to GGL1 geometry and uniforms."""

import argparse
import math
from itertools import chain
from pathlib import Path
import struct
import sys

import numpy as np

# Resolve the vendored modules in the checkout or the installed bundle before import.
host = Path(__file__).resolve().parent / "host"
if not host.is_dir():
    host = Path(__file__).resolve().parents[3] / "vendor/liquidglass/host"
sys.path.insert(0, str(host))
from lg_material.material_provider import MaterialProvider  # noqa: E402
from lg_renderer import FramePlan  # noqa: E402


class Plan(FramePlan):
    """Use extracted host arithmetic and draw ordering with an in-memory Vulkan sink."""

    def __init__(self, width: int, height: int):
        self.size = width, height
        self.spec = {"textures": {}, "pipelines": {}, "steps": []}
        self._pipelines = {}
        self._generic_configs = {}
        self.generic = False
        self.vertex_library = self.compile("lg_metal_vert.slang", LG_HALF=1)
        self.texture("background", self.size)
        self.texture("target", self.size)
        self.texture("attachment1", self.size, fmt=115)

    def texture(self, name, size, *, fmt=80, mips=1, **_):
        self.spec["textures"][name] = dict(w=size[0], h=size[1], fmt=fmt, mips=mips)

    @staticmethod
    def file(data):
        return bytes(data)

    @staticmethod
    def compile(source, **defines):
        return source, tuple(sorted(defines.items()))

    @staticmethod
    def shader(pipeline):
        source, defines = pipeline["lib"]
        flags = dict(defines)
        if source == "lg_metal_blur.slang":
            return {4: 0, 6: 1, 8: 2}[flags["LG_TAPS"]]
        if source == "lg_metal_glass.slang":
            return {
                "lg_glass_background_sdf": 4,
                "lg_glass_background_sdf_no_bleed": 5,
                "lg_glass_background": 10,
                "lg_glass_background_no_bleed": 11,
            }[pipeline["fs"]]
        if source == "lg_metal_sdf.slang":
            match flags["LG_SRC"], flags["LG_FX"], flags["LG_BLEND"]:
                case 4, 0, 0:
                    return 3
                case 0, 0, 43:
                    return 6
                case 1, 0, 43:
                    return 7
                case 2, 0, 0:
                    return {4: 12, 0: 13}[flags["LG_SHAPE"]]
                case 2, 0, 57:
                    return {4: 14, 0: 15}[flags["LG_SHAPE"]]
                case 3, 66, 43:
                    return 16
                case 2, 66, 43:
                    return {4: 8, 0: 9}[flags["LG_SHAPE"]]
        raise ValueError(f"unimplemented Vulkan specialization {pipeline}")

    def crop_to_effect(self) -> tuple[int, int, int, int]:
        """Find the source footprint and record its origin on the final viewport.
        Capture interpolates the original UVs and tap offsets in full-output space.
        """
        if not self.spec["steps"]:
            return 0, 0, 0, 0
        w, h = self.size
        lo = [w, h]
        hi = [0, 0]
        capture = next(
            (s["pass"]["draws"] for s in self.spec["steps"] if s["name"] == "capture"),
            [],
        )
        final = self.spec["steps"][-1]["pass"]["draws"]
        for in_capture, draw in chain(
            ((True, d) for d in capture), ((False, d) for d in final)
        ):
            vertex = draw["vbufs"][0]["file"]
            verts = list(struct.iter_unpack("<8f4e8x", vertex))
            indices = struct.unpack(f"<{draw['icount']}H", draw["idx"])
            if in_capture:
                tm = struct.unpack("<8f", draw["vbufs"][2]["file"])
                shader = self.shader(self.spec["pipelines"][draw["pipeline"]])
                taps = (
                    struct.unpack_from("<8f", draw["fbufs"][0]["file"])
                    if shader < 3
                    else (0, 0)
                )
            for axis, size in enumerate((w, h)):
                if in_capture:
                    # Texture-coordinate affine map, plus all hardware bilinear
                    # footprints. Both signs of the separated eight-tap offsets occur.
                    coords = [
                        (verts[i][4 + axis] * tm[axis] + tm[2 + axis]) * size
                        for i in indices
                    ]
                    pad = max(abs(t) for t in taps[axis::2]) * size + 1
                    a, b = math.floor(min(coords) - pad), math.ceil(max(coords) + pad)
                else:
                    coords = [verts[i][axis] for i in indices]
                    a = max(math.floor(min(coords)) - 1, draw["scissor"][axis])
                    b = min(
                        math.ceil(max(coords)) + 1,
                        draw["scissor"][axis] + draw["scissor"][axis + 2],
                    )
                lo[axis] = min(lo[axis], max(a, 0))
                hi[axis] = max(hi[axis], min(b, size))
        if any(a >= b for a, b in zip(lo, hi)):
            self.spec["steps"].clear()
            return 0, 0, 0, 0
        # Fragment derivatives in the distance and key/fill stages share a
        # framebuffer-aligned 2x2 quad. Preserve the original lane pairing.
        x, y = (v & ~1 for v in lo)
        rw, rh = min(w, (hi[0] + 1) & ~1) - x, min(h, (hi[1] + 1) & ~1) - y
        if min(rw, rh) <= 0:
            self.spec["steps"].clear()
            return 0, 0, 0, 0
        for draw in final:
            vx, vy, vw, vh, z0, z1 = draw["viewport"]
            draw["viewport"] = [vx - x, vy - y, vw, vh, z0, z1]
            sx, sy, sw, sh = draw["scissor"]
            left, top = max(x, sx), max(y, sy)
            draw["scissor"] = [
                min(rw, max(0, left - x)),
                min(rh, max(0, top - y)),
                max(0, min(x + rw, sx + sw) - left),
                max(0, min(y + rh, sy + sh) - top),
            ]
        self.size = rw, rh
        return x, y, rw, rh

    def pack(self) -> bytes:
        steps = self.spec["steps"]
        if not steps:
            # Keep the full output dimensions for an owned image. Empty programs
            # require no capture, shader, uniform storage or GPU submission.
            return struct.pack("<4sI2I68xI", b"GGL1", 3, *self.size, 2)
        order = [s["name"] for s in steps]
        if order not in (
            ["final"],
            ["capture", "pyramid", "final"],
            ["capture", "final"],
            ["capture", "pyramid", "sdf", "final"],
            ["capture", "sdf", "final"],
        ):
            raise ValueError("unsupported material pass sequence")
        capture = next(
            (s["pass"] for s in steps if s["name"] == "capture"),
            {"w": 0, "h": 0, "draws": []},
        )
        sdf = next((s["pass"] for s in steps if s["name"] == "sdf"), None)
        key_field = []
        final = []
        for draw in steps[-1]["pass"]["draws"]:
            defines = dict(self.spec["pipelines"][draw["pipeline"]]["lib"][1])
            (key_field if defines.get("LG_DEST") == 1 else final).append(draw)
        tex = self.spec["textures"]
        pyr = tex.get("pyramid", dict(w=0, h=0, mips=0))
        copy = bytes(28)
        if pyr["mips"]:
            dispatch = steps[1]["pass"]["dispatches"][0]
            copy = dispatch["buffers"][0]["file"]
            if len(copy) != 28:
                raise ValueError("invalid blur-copy parameters")
        arena = bytearray()
        offsets = {}

        def store(data: bytes, alignment: int) -> tuple[int, int]:
            offset = offsets.get(data)
            if offset is None or offset % alignment:
                arena.extend(bytes(-len(arena) % alignment))
                offset = offsets[data] = len(arena)
                arena.extend(data)
            return offset, len(data)

        # Keep the full-output raster grid when translating the final pass to a
        # crop. A non-binary viewport scale and translation can otherwise round
        # an edge onto opposite sides of a hardware subpixel halfway point.
        target_draws = steps[-1]["pass"]["draws"]
        vx, vy, full_w, full_h = target_draws[0]["viewport"][:4]
        pw, ph = (1 << (side - 1).bit_length() for side in self.size)
        projection = struct.pack(
            "<16f", 2 / pw, 0, 0, 0, 0, -2 / ph, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
        )
        capture_space = struct.pack("<4f", full_w, full_h, -vx, -vy)
        centered = {}

        def target_vertices(data):
            if data not in centered:
                result = bytearray(data)
                xy = np.ndarray(
                    (len(result) // 48, 2), "<f4", buffer=result, strides=(48, 4)
                )
                for axis, extent, center in (
                    (0, full_w, pw * 0.5 - vx),
                    (1, full_h, ph * 0.5 - vy),
                ):
                    shift = 23 - (int(extent) - 1).bit_length()
                    scaled = np.ldexp(xy[:, axis].astype(np.float64), shift)
                    lower = np.floor(scaled)
                    # Round to odd only where the input loses precision on this
                    # shared grid. It preserves the side of coarser rounding ties.
                    rounded = lower + (
                        (lower != scaled) & (np.remainder(lower, 2) == 0)
                    )
                    xy[:, axis] = np.ldexp(rounded, -shift) - center
                centered[data] = store(bytes(result), 4)
            return centered[data]

        records = bytearray()
        for draws in (capture["draws"], sdf["draws"] if sdf else [], key_field, final):
            for draw in draws:
                shader = self.shader(self.spec["pipelines"][draw["pipeline"]])
                vertex = {b["index"]: b["file"] for b in draw["vbufs"]}
                frag = {b["index"]: b["file"] for b in draw["fbufs"]}
                target = draws is final or draws is key_field
                records.extend(
                    struct.pack(
                        "<6I4f14I",
                        shader,
                        draw["icount"],
                        *draw["scissor"],
                        *((0, 0, pw, ph) if target else draw["viewport"][:4]),
                        *(
                            target_vertices(vertex[1])
                            if target
                            else store(vertex[1], 4)
                        ),
                        *store(draw["idx"], 2),
                        *store(projection if target else vertex[2], 256),
                        *store(vertex[3], 256),
                        *store(frag[1], 256),
                        *store(
                            capture_space if draws is capture["draws"] else frag[2], 256
                        ),
                        *store(frag[6], 256),
                    )
                )
        capture_texture = tex.get("capture", {"w": 0, "h": 0})
        dims = (
            *self.size,
            capture_texture["w"],
            capture_texture["h"],
            capture["w"],
            capture["h"],
            pyr["w"],
            pyr["h"],
            pyr["mips"],
            len(capture["draws"]),
            len(final),
            len(arena),
        )
        buf = bytearray(struct.pack("<4sI12I", b"GGL1", 3, *dims))
        buf.extend(copy)
        buf.extend(struct.pack("<I", int(sdf is not None or bool(key_field))))
        if sdf or key_field:
            t = tex.get("glass_sdf", {"w": 0, "h": 0})
            sdf = sdf or {"w": 0, "h": 0, "draws": []}
            buf.extend(
                struct.pack(
                    "<6I",
                    t["w"],
                    t["h"],
                    sdf["w"],
                    sdf["h"],
                    len(sdf["draws"]),
                    len(key_field),
                )
            )
        buf.extend(records)
        buf.extend(arena)
        return bytes(buf)


def element_plan(
    width: int,
    height: int,
    frame: tuple[float, ...],
    radius: float,
    style: str,
    appearance: str,
    key: bool,
    *,
    backing_scale: float,
) -> Plan:
    if not (1 <= width <= 16384 and 1 <= height <= 16384):
        raise ValueError("target exceeds the extracted Metal texture domain")
    if (
        not all(math.isfinite(x) for x in (*frame, radius))
        or min(frame[2:]) <= 0
        or radius < 0
    ):
        raise ValueError("invalid element geometry")
    p = MaterialProvider()
    p.update(
        dict(
            w=frame[2],
            h=frame[3],
            radius=radius,
            scale=backing_scale,
            style={"regular": 0, "clear": 1}[style],
            key=key,
            appearance=appearance,
        ),
        0.0,
    )
    plan = Plan(width, height)
    plan.glass(p.render_inputs(0.0), [frame])
    return plan


def group_plan(
    width: int,
    height: int,
    frames: list[tuple[float, ...]],
    radius: float,
    style: str,
    appearance: str,
    key: bool,
    spacing: float,
    corners: list[float] | None = None,
    *,
    backing_scale: float,
) -> Plan:
    if not frames or not (1 <= width <= 16384 and 1 <= height <= 16384):
        raise ValueError("invalid material target")
    if (
        not math.isfinite(radius)
        or radius < 0
        or not math.isfinite(spacing)
        or spacing < 0
    ):
        raise ValueError("invalid element radius or container spacing")
    for rect in frames:
        if (
            len(rect) != 4
            or not all(math.isfinite(v) for v in rect)
            or min(rect[2:]) <= 0
        ):
            raise ValueError("invalid element geometry")
    radii = corners if corners is not None else [radius] * len(frames)
    if len(radii) != len(frames) or any(not math.isfinite(r) or r < 0 for r in radii):
        raise ValueError("invalid element corners")
    provider = MaterialProvider()
    provider.update(
        dict(
            w=width,
            h=height,
            radius=radius,
            scale=backing_scale,
            style={"regular": 0, "clear": 1}[style],
            appearance=appearance,
            key=key,
            container=dict(
                size=(width, height),
                spacing=spacing,
                # The extracted AppKit registration assigns tag 1 to every untinted view.
                tags=[1] * len(frames),
                views=[
                    (x, height - y - h, w, h, r)
                    for (x, y, w, h), r in zip(frames, radii, strict=True)
                ],
            ),
        ),
        0.0,
    )
    plan = Plan(width, height)
    inputs = provider.render_inputs(0.0)
    # Consume the extracted layer tree after AppKit's coordinate conversion
    # and per-view corner clamping. Each face and SDF pass uses this order.
    elements = inputs["elements"]
    resolved = [(*layer["position"], *layer["bounds"][2:]) for layer in elements]
    plan.glass(inputs, resolved)
    return plan


def configured_plan(width, height, frame, radius, kind, encoded, scale=1.0):
    if not 1 <= kind <= 8:
        raise ValueError("unknown material")
    if not math.isfinite(scale) or scale <= 0:
        raise ValueError("invalid material backing scale")
    active = kind <= 4
    style = "regular" if (kind - 1) % 4 < 2 else "clear"
    appearance = "light" if kind % 2 else "dark"
    if not encoded:
        return element_plan(
            width,
            height,
            frame,
            min(frame[2:]) * 0.5 if radius < 0 else radius,
            style,
            appearance,
            active,
            backing_scale=scale,
        )
    if len(encoded) < 16:
        raise ValueError("truncated element group")
    magic, count, spacing = struct.unpack_from("<4sId", encoded)
    if (
        magic not in (b"GGE1", b"GGE2")
        or len(encoded) != 16 + count * (40 if magic == b"GGE2" else 32)
        or not math.isfinite(spacing)
        or spacing < 0
    ):
        raise ValueError("invalid element group")
    if not count:
        return Plan(width, height)
    elements, radii = [], []
    for x, y, w, h, *corner in struct.iter_unpack(
        "<5d" if magic == b"GGE2" else "<4d", memoryview(encoded)[16:]
    ):
        elements.append(
            (frame[0] + x * scale, frame[1] + y * scale, w * scale, h * scale)
        )
        value = corner[0] if corner else -1.0
        if not math.isfinite(value) or (value < 0 and value != -1):
            raise ValueError("invalid element corner")
        r = value * scale if value >= 0 else radius
        radii.append(min(w, h) * scale * 0.5 if r < 0 else r)
    return group_plan(
        width,
        height,
        elements,
        radii[0],
        style,
        appearance,
        active,
        spacing * scale,
        radii,
        backing_scale=scale,
    )


def main() -> None:
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument(
        "--size", required=True, type=int, nargs=2, metavar=("WIDTH", "HEIGHT")
    )
    args.add_argument(
        "--rect", action="append", type=float, nargs=4, metavar=("X", "Y", "W", "H")
    )
    args.add_argument("--radius", type=float)
    args.add_argument(
        "--spacing", type=float, help="select a container with this pixel spacing"
    )
    args.add_argument(
        "--backing-scale",
        type=float,
        default=1.0,
        help="material display scale for the supplied target-pixel geometry",
    )
    args.add_argument("--style", choices=["regular", "clear"], default="regular")
    args.add_argument("--appearance", choices=["light", "dark"], default="light")
    args.add_argument("--inactive", action="store_true")
    args.add_argument("--output", type=Path)
    a = args.parse_args()
    w, h = a.size
    if not math.isfinite(a.backing_scale) or a.backing_scale <= 0:
        args.error("--backing-scale must be finite and positive")
    frames = [tuple(v) for v in (a.rect or [(0, 0, w, h)])]
    radius = min(min(v[2:]) for v in frames) * 0.5 if a.radius is None else a.radius
    if len(frames) > 1 or a.spacing is not None:
        data = group_plan(
            w,
            h,
            frames,
            radius,
            a.style,
            a.appearance,
            not a.inactive,
            a.spacing or 0,
            backing_scale=a.backing_scale,
        ).pack()
    else:
        data = element_plan(
            w,
            h,
            frames[0],
            radius,
            a.style,
            a.appearance,
            not a.inactive,
            backing_scale=a.backing_scale,
        ).pack()
    if a.output:
        a.output.write_bytes(data)
    else:
        sys.stdout.buffer.write(data)


if __name__ == "__main__":
    main()
