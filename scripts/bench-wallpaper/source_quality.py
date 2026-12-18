#!/usr/bin/env python3
"""Verify high-depth source colour, transparent resize and visible crop at a real wallpaper surface."""

import argparse
import json
import re
import shutil
import socket
import struct
import subprocess
import time
import zlib
from contextlib import ExitStack
from io import BytesIO
from pathlib import Path

import numpy as np
from PIL import Image, ImageCms
from visual import kdl_quote, private_session, stop


def png16(path, pixels, profile=None, orientation=1):
    height, width, bands = pixels.shape

    def chunk(kind, data):
        return (
            struct.pack(">I", len(data))
            + kind
            + data
            + struct.pack(">I", zlib.crc32(kind + data))
        )

    header = struct.pack(">2I5B", width, height, 16, {2: 4, 3: 2, 4: 6}[bands], 0, 0, 0)
    output = bytearray(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header))
    if profile:
        output.extend(chunk(b"iCCP", b"ICC\0\0" + zlib.compress(profile)))
    if orientation != 1:
        exif = Image.Exif()
        exif[274] = orientation
        output.extend(chunk(b"eXIf", exif.tobytes()[6:]))
    compressor = zlib.compressobj()
    encoded = bytearray()
    for row in pixels:
        encoded.extend(compressor.compress(b"\0" + row.astype(">u2").tobytes()))
    encoded.extend(compressor.flush())
    path.write_bytes(output + chunk(b"IDAT", encoded) + chunk(b"IEND", b""))


def linear_profile(srgb):
    # Keep D65/sRGB primaries while replacing each TRC with y = x. The three
    # tags commonly share storage; this representation also works for separate ones.
    data = bytearray(srgb)
    count = struct.unpack_from(">I", data, 128)[0]
    for i in range(count):
        kind, offset, size = struct.unpack_from(">4sII", data, 132 + 12 * i)
        if kind in (b"rTRC", b"gTRC", b"bTRC"):
            assert size >= 16
            data[offset : offset + size] = (
                b"para" + bytes(8) + struct.pack(">I", 65536) + bytes(size - 16)
            )
    data[84:100] = bytes(16)
    return bytes(data)


FIT_NAMES = ("fill", "fit", "stretch")
CROP_NAMES = ("center", "attention", "entropy", "low", "high")


def write_source_kdl(cfg_path: Path, source: Path, fit: int, crop: int, device: str) -> None:
    fit_str = FIT_NAMES[fit]
    crop_attr = f' crop={kdl_quote(CROP_NAMES[crop])}' if fit == 0 else ""
    cfg_path.write_text(
        "schema 1\n\n"
        f"wallpaper device={kdl_quote(device)} {{\n"
        '    output "*" interval="0s" shuffle=#false gamemode=#false {\n'
        '        transition enabled=#false duration="0.1s"\n'
        f"        image {kdl_quote(str(source))} fit={kdl_quote(fit_str)}{crop_attr}\n"
        "    }\n"
        "}\n"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--render-node", default="/dev/dri/renderD128")
    parser.add_argument("--device", default="discrete")
    parser.add_argument("--labwc", default=shutil.which("labwc"))
    parser.add_argument("--grim", default=shutil.which("grim"))
    parser.add_argument("--size", type=str, help="Wayland output WIDTHxHEIGHT")
    parser.add_argument(
        "--set-mode",
        help="alternative display-control executable taking WIDTH HEIGHT SCALE",
    )
    parser.add_argument("--wlr-randr", default=shutil.which("wlr-randr"))
    parser.add_argument(
        "--vips",
        default=shutil.which("vips"),
        help="libvips CLI used as independent opaque crop reference",
    )

    parser.add_argument(
        "--observe", action="store_true", help="record mismatches without failing"
    )
    args = parser.parse_args()
    root = args.output.resolve()
    results = {}
    with ExitStack() as stack:
        env = private_session(root, args.render_node, stack, args.labwc)
        if args.size:
            width, height = map(int, args.size.lower().split("x"))
            if args.set_mode:
                command = [args.set_mode, str(width), str(height), "1"]
            elif args.wlr_randr:
                command = [
                    args.wlr_randr,
                    "--output",
                    "HEADLESS-1",
                    "--custom-mode",
                    f"{width}x{height}@60Hz",
                ]
            else:
                parser.error("--size requires wlr-randr or --set-mode")
            cmd_env = env.copy()
            cmd_env.pop("WAYLAND_DEBUG", None)
            subprocess.run(command, env=cmd_env, check=True, capture_output=True)

        cfg_path = root / "wallpaper-quality.kdl"
        sock_path = root / "runtime/control.sock"
        run_env = env | {"GAYBAR_CONTROL_SOCKET": str(sock_path)}
        reload_env = {k: v for k, v in run_env.items() if k != "WAYLAND_DEBUG"}
        log = root / "client.log"
        stream = stack.enter_context(log.open("wb"))
        worker = None
        attach = re.compile(r"wl_surface#\d+\.attach\(wl_buffer#")

        def render(source, fit=2, crop=0):
            nonlocal worker
            write_source_kdl(cfg_path, Path(source), fit, crop, args.device)
            previous = len(attach.findall(log.read_text())) if log.exists() else 0
            if worker is None:
                worker = subprocess.Popen(
                    [str(args.worker), "run", "-c", str(cfg_path)],
                    env=run_env,
                    stdout=stream,
                    stderr=subprocess.STDOUT,
                )
                stack.callback(stop, worker)
            else:
                subprocess.run(
                    [str(args.worker), "reload", "--wait"],
                    env=reload_env,
                    check=True,
                    capture_output=True,
                )
            deadline = time.monotonic() + 12
            while len(attach.findall(log.read_text())) <= previous:
                if worker.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"no new surface frame for {source}: {log}")
                time.sleep(0.01)
            # The next screencopy may already be scheduled before the asynchronous
            # buffer import. A second compositor-driven capture crosses that boundary.
            for _ in range(2):
                raw = subprocess.check_output(
                    [args.grim, "-o", "HEADLESS-1", "-"],
                    env=reload_env,
                    stderr=subprocess.DEVNULL,
                )
            return np.asarray(Image.open(BytesIO(raw)).convert("RGB"))

        def check(name, observed, expected):
            results[name] = {
                "observed": observed,
                "expected": expected,
                "pass": observed == expected,
            }

        srgb = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
        linear = linear_profile(srgb)
        values = np.array(
            [
                0,
                32,
                64,
                128,
                192,
                255,
                256,
                400,
                512,
                640,
                8192,
                16384,
                24576,
                32768,
                49152,
                65535,
            ],
            np.uint16,
        )
        v = values.astype(float) / 65535
        reference = (
            np.rint(
                255
                * np.where(v <= 0.0031308, 12.92 * v, 1.055 * v ** (1 / 2.4) - 0.055)
            )
            .astype(int)
            .tolist()
        )
        pixels = np.full((64, 512, 4), 65535, np.uint16)
        pixels[:, :, 3] = np.repeat(values, 32)
        for label, profile, orientation, bands in [
            ("rgb", None, 1, 4),
            ("orientation", None, 6, 4),
            ("tagged", srgb, 1, 4),
            ("linear-tag", linear, 1, 4),
            ("grey", None, 1, 2),
        ]:
            source = root / (label + ".png")
            png16(
                source,
                pixels if bands == 4 else pixels[:, :, [0, 3]],
                profile,
                orientation,
            )
            frame = render(source)
            h, w = frame.shape[:2]
            positions = (np.arange(16) + 0.5) / 16
            samples = (
                frame[h // 2, (positions * w).astype(int), 0]
                if orientation == 1
                else frame[(positions * h).astype(int), w // 2, 0]
            )
            check(label, samples.tolist(), reference)
        color = np.full((24, 32, 4), 32768, np.uint16)
        for label, profile, expected in [
            ("linear-colour", linear, [137] * 3),
            ("srgb-colour", None, [92] * 3),
        ]:
            source = root / (label + ".png")
            png16(source, color, profile)
            check(label, render(source)[h // 2, w // 2].tolist(), expected)
        # Every output pixel covers equal opaque red and fully transparent cyan.
        checker = np.empty((2 * h, 2 * w, 4), np.uint16)
        checker[::2, ::2] = checker[1::2, 1::2] = [65535, 0, 0, 65535]
        checker[::2, 1::2] = checker[1::2, ::2] = [0, 65535, 65535, 0]
        source = root / "checker.png"
        png16(source, checker)
        check("checker", render(source)[h // 2, w // 2].tolist(), [188, 0, 0])
        # Nominal "linear" native source thumbnails can prefilter WebP in
        # its encoded transfer function or resize untagged gray in GREY16.
        del checker
        mask = np.empty((2 * h, 2 * w), np.uint8)
        mask[::2, ::2] = mask[1::2, 1::2] = 0
        mask[::2, 1::2] = mask[1::2, ::2] = 1
        for label, depth, suffix in [
            ("grey8-checker", np.uint8, ".png"),
            ("grey16-checker", np.uint16, ".png"),
            ("lossless-webp", np.uint8, ".webp"),
        ]:
            code = np.iinfo(depth).max
            data = mask.astype(depth) * code
            source = root / (label + suffix)
            if suffix == ".webp":
                Image.fromarray(np.repeat(data[:, :, None], 3, axis=2)).save(
                    source, lossless=True
                )
            else:
                Image.fromarray(data).save(source)
            check(label, render(source)[h // 2, w // 2].tolist(), [188] * 3)
        # Alternate subpixel-width geometry in SVG user coordinates. Sampling
        # its initial 16-pixel raster makes every stripe uniformly gray.
        source = root / "stripes.svg"
        geometry = "".join(
            f'<rect x="{i + 0.25}" y="0" width=".5" height="16" fill="white"/>'
            for i in range(16)
        )
        source.write_text(
            f'<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">{geometry}</svg>'
        )
        stripes = render(source)
        coords = (np.array([0.1, 0.5, 0.9, 1.1, 1.5, 1.9]) * w / 16).astype(int)
        check(
            "vector raster size",
            stripes[h // 2, coords, 0].tolist(),
            [0, 255, 0, 0, 255, 0],
        )
        pixels = np.zeros((128, 512, 4), np.uint16)
        rng = np.random.default_rng(4819)
        pixels[:, :330, :3] = rng.integers(
            0, 65536, size=(128, 330, 3), dtype=np.uint16
        )
        pixels[:, 355:, :] = [65535, 0, 0, 65535]
        pixels[::3, 355:, :3] = [0, 65535, 65535]
        alpha, plain = root / "visible-hidden.png", root / "already-matted.png"
        png16(alpha, pixels)
        opaque = pixels[:, :, :3].copy()
        opaque[pixels[:, :, 3] == 0] = 0
        png16(plain, opaque)
        for fit, crop, name in [
            (0, i, label)
            for i, label in enumerate(("centre", "attention", "entropy", "low", "high"))
        ] + [(1, 0, "fit"), (2, 0, "stretch")]:
            first, second = render(alpha, fit, crop), render(plain, fit, crop)
            check(name, int(np.count_nonzero(first != second)), 0)
            if args.vips:
                ref_path = root / f"opaque-expected-{name}.png"
                cmd = [
                    args.vips,
                    "thumbnail",
                    str(plain),
                    str(ref_path),
                    str(w),
                    f"--height={h}",
                    "--linear",
                    "--output-profile=srgb",
                ]
                if fit == 0:
                    cmd.append("--crop=" + name)
                if fit == 2:
                    cmd.append("--size=force")
                subprocess.run(cmd, check=True, capture_output=True)
                with Image.open(ref_path) as ref:
                    reference_image = ref.convert("RGB")
                if reference_image.size != (w, h):
                    assert fit == 1
                    canvas = Image.new("RGB", (w, h))
                    canvas.paste(
                        reference_image,
                        (
                            (w - reference_image.width) // 2,
                            (h - reference_image.height) // 2,
                        ),
                    )
                    reference_image = canvas
                check(
                    "libvips reference " + name,
                    int(np.count_nonzero(first != np.asarray(reference_image))),
                    0,
                )
            if name == "fit":
                check(
                    "black letterbox",
                    int(first[: h // 8].max()) + int(first[-h // 8 :].max()),
                    0,
                )
        worker.terminate()
        rc = worker.wait(timeout=6)
        check("worker exit", rc in (0, 143, -15), True)
        check(
            "validation errors",
            len(re.findall(r"\[Vulkan ERROR\]|Validation Error:", log.read_text())),
            0,
        )
    (root / "summary.json").write_text(json.dumps(results, indent=2))
    failures = [name for name, row in results.items() if not row["pass"]]
    print(
        f"{len(results) - len(failures)} of {len(results)} checks passed. Failures: {failures}. {root / 'summary.json'}"
    )
    if failures and not args.observe:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
