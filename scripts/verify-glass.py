"""Compare Vulkan blur levels and finished materials with saved QuartzCore outputs."""

import argparse
from collections import Counter
from contextlib import contextmanager
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import random
import struct

import numpy as np
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests/helpers/glass_ref"))
from prepare import Plan, configured_plan, element_plan, group_plan
from lg_material.material_provider import MaterialProvider


def bgra(rgba: bytes) -> bytes:
    b = bytearray(rgba)
    b[::4], b[2::4] = b[2::4], b[::4]
    return bytes(b)


def crop(image: bytes, width: int, rect: tuple[int, int, int, int]) -> bytes:
    x, y, w, h = rect
    return b"".join(
        image[(r * width + x) * 4 : (r * width + x + w) * 4] for r in range(y, y + h)
    )


def delta(a: bytes, b: bytes) -> tuple[int, int]:
    errors = Counter(abs(x - y) for x, y in zip(a, b, strict=True))
    return len(a) - errors[0], max(errors)


def check_reference_plan(plan, archive, directory):
    """Compare prepared draws and dispatches before Vulkan-specific packing."""

    def resolve(value, spec, saved):
        if isinstance(value, (list, tuple)):
            return [resolve(v, spec, saved) for v in value]
        if not isinstance(value, dict):
            return value
        result = {}
        for key, item in value.items():
            if key in ("lib", "vlib"):
                continue  # Compiled Metal libraries and Vulkan shader modules differ.
            if key == "pipeline":
                item = spec["pipelines"][item]
            elif saved and key in ("file", "idx") and item.startswith("input_"):
                item = (directory / item).read_bytes()
            result[key] = resolve(item, spec, saved)
        return result

    for expected, actual in zip(archive["steps"], plan.spec["steps"], strict=True):
        if resolve(expected, archive, True) != resolve(actual, plan.spec, False):
            raise AssertionError(
                f"{directory.parent.name}: prepared {expected['name']} pass differs"
            )


def check_pyramid(driver, shaders, scratch, dims, uniforms, source, expected, name):
    (scratch / "dims").write_text(" ".join(map(str, dims)))
    target = scratch / "pyramid.rgba"
    subprocess.run(
        [
            driver,
            shaders / "copy.spv",
            shaders / "down.spv",
            scratch / "dims",
            uniforms,
            source,
            target,
        ],
        check=True,
    )
    actual = bgra(target.read_bytes())
    if actual != expected:
        mismatch, peak = delta(actual, expected)
        raise SystemExit(
            f"{name}: {mismatch} blur channels differ, maximum error {peak}"
        )


def check_downsample_levels(extraction, driver, shaders, scratch):
    captures = extraction / "work/harness/runs/blur_agx2"
    spec = json.loads((captures / "spec.json").read_text())
    outputs = {
        job["outs"][0]["tex"]: job
        for job in spec["computes"]
        if job["kernel"]
        == dict(lib="apple", fn="variable_blur_downsample_compute_agx2")
    }
    counts = []
    for name, job in outputs.items():
        tex = spec["textures"][name]
        if tex["fmt"] != 80 or not name.endswith("_a0"):  # MTLPixelFormatBGRA8Unorm
            continue
        src, dst, w, h, _, _ = struct.unpack(
            "<4H2f", (captures / job["buffers"][0]["file"]).read_bytes()
        )
        sizes = [
            (max(1, tex["w"] >> i), max(1, tex["h"] >> i)) for i in range(tex["mips"])
        ]
        if dst != src + 1 or sizes[dst] != (w, h):
            raise ValueError(f"{name}: invalid captured mip extents")
        offset = sum(sw * sh * 4 for sw, sh in sizes[:src])
        sw, sh = sizes[src]
        start = offset + sw * sh * 4
        end = start + w * h * 4
        source = scratch / "level.bgra"
        source.write_bytes((captures / tex["file"]).read_bytes()[offset:start])
        reference = (captures / job["outs"][0]["file"]).read_bytes()[start:end]
        repeat = outputs[name[:-1] + "1"]
        if (
            len(reference) != w * h * 4
            or (captures / repeat["outs"][0]["file"]).read_bytes()[start:end]
            != reference
        ):
            raise ValueError(f"{name}: missing or inconsistent QuartzCore output")
        check_pyramid(
            driver,
            shaders,
            scratch,
            (sw, sh, w, h, 1),
            "--downsample",
            source,
            reference,
            name,
        )
        counts.append(len(reference))
    if len(counts) != 19:
        raise ValueError(
            f"expected nineteen BGRA8 downsample captures, found {len(counts)}"
        )
    print(
        json.dumps(
            dict(
                stage="downsample",
                levels=len(counts),
                bytes=sum(counts),
                differing_channels=0,
                max_channel_error=0,
            )
        ),
        flush=True,
    )
    # A one-dimensional quadratic ramp places linear samples on exact 1/32-byte
    # boundaries. The reference uses ties-up at 1/16 byte, then the extracted
    # binary16 diamond. Ties-even would change output texels 10 and 14.
    source = scratch / "ramp.bgra"
    source.write_bytes(bytes((i * (i + 12)) % 256 for i in range(33) for _ in range(4)))
    samples = [
        16,
        43,
        82,
        130,
        172,
        175,
        146,
        150,
        162,
        146,
        131,
        116,
        116,
        119,
        129,
        124,
    ]
    expected = bytes(channel for channel in samples for _ in range(4))
    for dims in ((33, 1, 16, 1, 1), (1, 33, 1, 16, 1)):
        check_pyramid(
            driver,
            shaders,
            scratch,
            dims,
            "--downsample",
            source,
            expected,
            f"{dims[0]}x{dims[1]} halfway ramp",
        )
    print(
        json.dumps(
            dict(
                stage="halfway-ramps",
                levels=2,
                bytes=2 * len(expected),
                differing_channels=0,
                max_channel_error=0,
            )
        ),
        flush=True,
    )


def check_provider_inputs():
    """Build the expected AppKit inputs directly, independent of the wire adapter."""
    width, height = 341, 127
    origin = (17.5, 11.25)
    frame = (*origin, 209, 69)
    # Wire rows are surface-local and y-down. AppKit uses a bottom-left origin.
    rows = ((7, 4, 48, 26, -1), (62, 9, 37, 18, 3.5))
    checks = 0
    for style, appearance, active, kind in (
        (0, "light", True, 1),
        (1, "dark", False, 8),
    ):
        for scale in (1.0, 1.25, 1.5, 2.0):
            for count, spacing in ((0, 0), (1, 0), (1, 21), (2, 21)):
                options = dict(
                    style=style, appearance=appearance, key=active, scale=scale
                )
                encoded = b""
                if count:
                    views = [
                        (
                            origin[0] + x * scale,
                            height - origin[1] - (y + h) * scale,
                            w * scale,
                            h * scale,
                            scale * (h / 2 if r < 0 else r),
                        )
                        for x, y, w, h, r in rows[:count]
                    ]
                    options.update(
                        w=width,
                        h=height,
                        radius=views[0][-1],
                        container=dict(
                            size=(width, height),
                            views=views,
                            spacing=spacing * scale,
                            tags=[1] * count,
                        ),
                    )
                    encoded = struct.pack("<4sId", b"GGE2", count, spacing) + b"".join(
                        struct.pack("<5d", *row) for row in rows[:count]
                    )
                else:
                    options.update(w=209, h=69, radius=34.5)
                provider = MaterialProvider()
                provider.update(options, 0.0)
                material = provider.render_inputs(0.0)
                expected = Plan(width, height)
                if count:
                    frames = [
                        (*layer["position"], *layer["bounds"][2:])
                        for layer in material["elements"]
                    ]
                else:
                    frames = [frame]
                expected.glass(material, frames)
                actual = configured_plan(width, height, frame, -1, kind, encoded, scale)
                assert actual.pack() == expected.pack(), (kind, scale, count, spacing)
                checks += 1
    print(json.dumps(dict(stage="provider-inputs", matched=checks)))


@contextmanager
def owned_renderer():
    library = ctypes.CDLL(
        os.environ.get("GAYBAR_GLASS_LIBRARY", "libgaybar-glass.so.1")
    )
    device = ctypes.c_void_p()
    render = library.gb_glass_owned_render
    render.argtypes = [
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_uint64,
    ]
    render.restype = ctypes.c_int
    close = library.gb_glass_owned_close
    close.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    close.restype = None

    def draw(plan, pixels):
        program = plan.pack()
        source = np.ascontiguousarray(pixels)
        target = np.empty_like(source)
        status = render(
            ctypes.byref(device),
            program,
            len(program),
            source.ctypes.data,
            target.ctypes.data,
            source.nbytes,
            200 << 20,
        )
        if status:
            raise OSError(-status, os.strerror(-status))
        return target

    try:
        yield draw
    finally:
        close(ctypes.byref(device))


def check_crop(draw, plan, bg, context):
    full = draw(plan, bg)
    x, y, w, h = plan.crop_to_effect()
    visible = w > 0 and h > 0
    assembled = bg.copy()
    if visible:
        assembled[y : y + h, x : x + w] = draw(plan, bg[y : y + h, x : x + w])
    if not np.array_equal(assembled, full):
        raise AssertionError(f"cropped and complete frames differ: {context}")
    return visible


def check_placements(draw) -> None:
    cases = [
        (287, 149, [(3.25, 0.5, 119, 35), (126.75, 3.75, 69, 29)], 12, True),
        (287, 149, [(28.125, 8.375, 191.25, 47.5)], 0, True),
        (321, 155, [(95, 18, 66, 20), (168, 18, 31, 20)], 10, True),
        (167, 65, [(2, 2, 12, 7)], 2, True),
        (8, 4, [(1, 1, 2, 2)], 1, True),
        (8, 4, [(1, 1, 2, 2), (4, 1, 2, 2)], 1, True),
        (32, 7, [(999, 3, 8, 6)], 3, False),
        (1, 1, [(0, 0, 1, 1)], 0.5, True),
    ]
    rng = np.random.default_rng(426)
    visible = culled = 0
    for w, h, frames, radius, expect_ink in cases:
        bg = rng.integers(0, 256, size=(h, w, 4), dtype="u1")
        bg[:, :, 3] = 255
        for style in ("regular", "clear"):
            for appearance in ("light", "dark"):
                for active in (True, False):
                    if len(frames) == 1:
                        plan = element_plan(
                            w,
                            h,
                            frames[0],
                            radius,
                            style,
                            appearance,
                            active,
                            backing_scale=1,
                        )
                    else:
                        plan = group_plan(
                            w,
                            h,
                            frames,
                            radius,
                            style,
                            appearance,
                            active,
                            22.5,
                            backing_scale=1,
                        )
                    context = (w, h, frames, style, appearance, active)
                    assert check_crop(draw, plan, bg, context) == expect_ink, context
                    visible += expect_ink
                    culled += not expect_ink
    # The first geometry straddles a hardware raster rounding point. The wide
    # scene exercises full-output capture interpolation near the far edge.
    for w, h, frames, corners, spacing in (
        (
            411,
            119,
            [
                (
                    204.64900841085804,
                    44.09017261801968,
                    24.058346448659698,
                    75.65970371440937,
                ),
                (
                    287.8329905367372,
                    65.40840665542152,
                    66.69291847893336,
                    69.64511013912876,
                ),
            ],
            [1, 35],
            2.276304935512875,
        ),
        (
            16383,
            63,
            [
                (
                    13406.833691170561,
                    39.668201105117,
                    4697.37753777754,
                    3.417969022280397,
                ),
                (
                    9013.881586319605,
                    13.205363135010067,
                    3414.7370847772095,
                    29.07485022231343,
                ),
            ],
            [35, 21],
            26.785589025374666,
        ),
    ):
        for appearance in ("light", "dark"):
            bg = rng.integers(0, 256, size=(h, w, 4), dtype="u1")
            bg[:, :, 3] = 255
            plan = group_plan(
                w,
                h,
                frames,
                corners[0],
                "clear",
                appearance,
                True,
                spacing,
                corners,
                backing_scale=2,
            )
            assert check_crop(draw, plan, bg, (w, h, appearance))
            visible += 1
    print(
        json.dumps(
            dict(
                stage="placements", visible=visible, culled=culled, max_channel_error=0
            )
        )
    )


def stress_placements(draw):
    counts = Counter()
    for count, seed, image_seed, widths, heights in (
        (
            200,
            260611,
            60130,
            [99, 117, 165, 233, 257, 319, 411],
            [31, 97, 119, 141, 195, 267],
        ),
        (
            2400,
            941727,
            661233,
            [71, 111, 153, 221, 261, 397, 511, 717, 767],
            [47, 83, 111, 155, 183, 247],
        ),
        (
            500,
            807895,
            653897,
            [1023, 1279, 1921, 3199, 3839, 4096],
            [39, 47, 65, 87, 131],
        ),
        (200, 171803, 8923, [6143, 8191, 8192, 12287, 16383, 16384], [25, 37, 45, 63]),
    ):
        geometry = random.Random(seed)
        images = np.random.default_rng(image_seed)
        for i in range(count):
            w, h = geometry.choice(widths), geometry.choice(heights)
            frames = [
                (
                    geometry.uniform(-15, w - 5),
                    geometry.uniform(-12, h - 3),
                    geometry.uniform(3, 0.35 * w),
                    geometry.uniform(3, 0.64 * h),
                )
                for _ in range(geometry.choice([1, 2, 3]))
            ]
            radii = [geometry.choice([0, 0.5, 0.31, 1, 12, 21, 35]) for _ in frames]
            spacing = geometry.uniform(0, 29)
            material = (
                geometry.choice(["regular", "clear"]),
                geometry.choice(["light", "dark"]),
                geometry.choice([True, False]),
            )
            if len(frames) == 1:
                plan = element_plan(
                    w, h, frames[0], radii[0], *material, backing_scale=2
                )
            else:
                plan = group_plan(
                    w, h, frames, radii[0], *material, spacing, radii, backing_scale=2
                )
            pixels = images.integers(0, 256, (h, w, 4), dtype="u1")
            pixels[:, :, 3] = 255
            try:
                visible = check_crop(
                    draw, plan, pixels, (seed, i, w, h, frames, radii, material)
                )
                counts["visible" if visible else "culled"] += 1
            except OSError as error:
                field = plan.spec["textures"].get("glass_sdf")
                if (
                    error.errno != errno.ERANGE
                    or not field
                    or max(field["w"], field["h"]) <= 16384
                ):
                    raise
                counts["oversized"] += 1
    assert counts == {"visible": 3280, "culled": 14, "oversized": 6}, counts
    print(json.dumps(dict(stage="stress-placements", **counts)))


def main() -> None:
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("extraction", type=Path)
    args.add_argument(
        "--driver",
        type=Path,
        help="compiled tests/helpers/glass_frame.c for full frame verification",
    )
    args.add_argument("--pyramid-driver", type=Path)
    args.add_argument(
        "--pyramid-only",
        action="store_true",
        help="verify the compute blur on a device without raster-stage FP16 I/O",
    )
    args.add_argument("--shaders", type=Path, required=True)
    args.add_argument(
        "--max-error",
        type=int,
        help="fail when a final channel exceeds this absolute error",
    )
    args.add_argument(
        "--max-group-error",
        type=int,
        help="separate final tolerance for merged elements",
    )
    args.add_argument(
        "--max-differences",
        nargs=3,
        type=int,
        metavar=("FINAL", "DISTANCE", "HIGHLIGHT"),
        help="bound total differing full-frame BGRA8 channels and FP16 field components",
    )
    args.add_argument(
        "--timings",
        action="store_true",
        help="also record GPU timestamps for complete material draws",
    )
    args.add_argument(
        "--placements",
        action="store_true",
        help="also check fractional, clipped, tiny and off-output geometry on high-entropy backdrops",
    )
    args.add_argument(
        "--stress-placements",
        action="store_true",
        help="replay 3,300 seeded full-frame/crop comparisons up to 16,384 pixels wide",
    )
    a = args.parse_args()
    if not a.pyramid_only:
        check_provider_inputs()
    if not a.pyramid_only and not a.driver:
        args.error("frame verification requires --driver")
    if a.pyramid_only and (
        not a.pyramid_driver
        or a.placements
        or a.stress_placements
        or a.timings
        or a.max_error is not None
        or a.max_group_error is not None
        or a.max_differences is not None
    ):
        args.error(
            "--pyramid-only requires a pyramid driver and takes no frame options"
        )
    runs = a.extraction / "work/finish/renderer/runs"
    seen = set()
    differences = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        if a.pyramid_driver:
            check_downsample_levels(
                a.extraction, a.pyramid_driver.resolve(), a.shaders, t
            )
        for run in sorted(runs.iterdir(), reverse=True):
            report = run / "result.json"
            if not report.exists():
                continue
            result = json.loads(report.read_text())
            name = result.get("variant", "")
            if name in seen or name not in {
                f"{s}_{c}_{k}"
                for s in ("regular", "clear", "container")
                for c in ("light", "dark")
                for k in ("key", "nokey")
            }:
                continue
            if result.get("pixel_differences") != 0:
                continue
            inputs = json.loads((run / "inputs.json").read_text())
            if set(inputs) - {
                "w",
                "h",
                "radius",
                "style",
                "appearance",
                "key",
                "container",
            }:
                continue
            spec = json.loads((run / "plan/spec.json").read_text())
            # The archive also contains cached-SDF, generic, luma and older
            # diagnostic split-pass recordings of the same named materials.
            phases = [
                "capture",
                "pyramid",
                *(["sdf"] if "container" in inputs else []),
                "final",
            ]
            if result.get("steps") != phases or any(
                p["fs"] == "generic_frag" for p in spec["pipelines"].values()
            ):
                continue
            seen.add(name)
            src = spec["textures"]["background"]
            width, height = src["w"], src["h"]
            frame = (
                (width - inputs["w"]) / 2,
                (height - inputs["h"]) / 2,
                inputs["w"],
                inputs["h"],
            )
            if a.pyramid_driver:
                capture = spec["textures"]["capture"]
                pyramid = spec["textures"]["pyramid"]
                dims = (
                    capture["w"],
                    capture["h"],
                    pyramid["w"],
                    pyramid["h"],
                    pyramid["mips"],
                )
                dispatch = next(s for s in spec["steps"] if s["name"] == "pyramid")[
                    "pass"
                ]["dispatches"][0]
                uniforms = run / "plan" / dispatch["buffers"][0]["file"]
                expected = (run / "out_pyramid.bin").read_bytes()
                check_pyramid(
                    a.pyramid_driver.resolve(),
                    a.shaders,
                    t,
                    dims,
                    uniforms,
                    run / "out_capture.bin",
                    expected,
                    name,
                )
                print(
                    json.dumps(
                        dict(
                            variant=name,
                            stage="pyramid",
                            bytes=len(expected),
                            differing_channels=0,
                            max_channel_error=0,
                        )
                    ),
                    flush=True,
                )
            if a.pyramid_only:
                continue
            original = (run / "plan" / src["file"]).read_bytes()
            reference = (run / "reference.bin").read_bytes()
            full = b""
            for cropped in (False, True):
                if "container" in inputs:
                    container = inputs["container"]
                    elements = [
                        (x, height - y - eh, ew, eh)
                        for x, y, ew, eh, _ in container["views"]
                    ]
                    plan = group_plan(
                        width,
                        height,
                        elements,
                        inputs["radius"],
                        "regular" if inputs["style"] == 0 else "clear",
                        inputs["appearance"],
                        inputs["key"],
                        container["spacing"],
                        [row[4] for row in container["views"]],
                        backing_scale=inputs.get("scale", 2.0),
                    )
                else:
                    plan = element_plan(
                        width,
                        height,
                        frame,
                        inputs["radius"],
                        name.split("_")[0],
                        inputs["appearance"],
                        inputs["key"],
                        backing_scale=inputs.get("scale", 2.0),
                    )
                if not cropped:
                    check_reference_plan(plan, spec, run / "plan")
                rect = plan.crop_to_effect() if cropped else (0, 0, width, height)
                (t / "geometry.ggl").write_bytes(plan.pack())
                (t / "src.bgra").write_bytes(crop(original, width, rect))
                distance_files = (
                    [t / "distance.f16", t / "highlight.f16"]
                    if "container" in inputs and not cropped
                    else []
                )
                measurement = subprocess.run(
                    [
                        a.driver.resolve(),
                        a.shaders.resolve(),
                        t / "geometry.ggl",
                        t / "src.bgra",
                        t / "capture.rgba",
                        t / "final.rgba",
                        *distance_files,
                        *(["--timings"] if a.timings else []),
                    ],
                    check=True,
                    stdout=subprocess.PIPE,
                    text=True,
                )
                for row in measurement.stdout.splitlines():
                    print(
                        json.dumps(dict(variant=name, crop=rect, **json.loads(row))),
                        flush=True,
                    )
                for observed, expected in zip(
                    distance_files, ["out_sdf.bin", "out_final_attachment1.bin"]
                ):
                    left = np.fromfile(observed, dtype="<f2").astype(np.float32)
                    right = np.fromfile(run / expected, dtype="<f2").astype(np.float32)
                    if left.shape != right.shape:
                        raise SystemExit(f"{name} {expected} dimensions differ")
                    errors = np.abs(left - right)
                    differences[expected] += int(np.count_nonzero(errors))
                    peak = float(errors.max())
                    if not np.isfinite(peak) or peak > 0.0625:
                        raise SystemExit(
                            f"{name} {expected} exceeds measured FP16 field error: {peak}"
                        )
                    print(
                        json.dumps(
                            dict(
                                variant=name,
                                stage=expected,
                                channels=errors.size,
                                differing_channels=int(np.count_nonzero(errors)),
                                max_abs=peak,
                            )
                        ),
                        flush=True,
                    )
                actual = bgra((t / "final.rgba").read_bytes())
                if not cropped:
                    full = actual
                elif actual != crop(full, width, rect):
                    raise SystemExit(
                        f"{name} cropped render differs from the complete Vulkan frame"
                    )
                cap_delta = delta(
                    bgra((t / "capture.rgba").read_bytes()),
                    (run / "out_capture.bin").read_bytes(),
                )
                if cap_delta[0]:
                    raise SystemExit(
                        f"{name} capture differs in {cap_delta[0]} samples"
                    )
                oracle = crop(reference, width, rect) if cropped else reference
                diff = delta(actual, oracle)
                if not cropped:
                    differences["final"] += diff[0]
                print(
                    json.dumps(
                        dict(
                            variant=name,
                            fixture=run.name,
                            crop=rect,
                            capture=cap_delta,
                            differing_channels=diff[0],
                            max_channel_error=diff[1],
                            channels=len(actual),
                            oracle_sha256=hashlib.sha256(oracle).hexdigest(),
                            native_sha256=hashlib.sha256(actual).hexdigest(),
                        )
                    ),
                    flush=True,
                )
                tolerance = (
                    a.max_group_error
                    if "container" in inputs and a.max_group_error is not None
                    else a.max_error
                )
                if tolerance is not None and diff[1] > tolerance:
                    raise SystemExit(f"{name} exceeds {tolerance} codes")
    if len(seen) != 12:
        raise SystemExit(
            f"expected all twelve analytic and container materials, found {sorted(seen)}"
        )

    if a.max_differences is not None:
        for stage, limit in zip(
            ("final", "out_sdf.bin", "out_final_attachment1.bin"), a.max_differences,
            strict=True,
        ):
            if differences[stage] > limit:
                raise SystemExit(f"{stage}: {differences[stage]} differing channels exceed {limit}")

    if a.placements or a.stress_placements:
        with owned_renderer() as draw:
            check_placements(draw)
            if a.stress_placements:
                stress_placements(draw)


if __name__ == "__main__":
    main()
