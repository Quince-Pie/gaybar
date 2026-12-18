#!/usr/bin/env python3
"""Build and qualify the actual wallpaper texture preparation and its alternatives."""

import argparse
import csv
from pathlib import Path
import os
import shlex
import subprocess
from PIL import Image
from gpu import build, executable

METHODS = {
    "readiness": [
        "original",
        "pooled",
        "batched",
        "pipeline",
        "host-anon",
        "linear-cached",
        "linear-local",
        "delivered",
    ],
    "stream": [
        "pooled",
        "pooled-local",
        "stripe1",
        "stripe4",
        "stripe16",
        "stripe-local4",
        "delivered",
    ],
    "frames": ["original", "linear-cached", "linear-local", "delivered"],
    "plain": ["original", "linear-local", "delivered"],
    "contract": [
        "original",
        "pooled",
        "batched",
        "pipeline",
        "pooled-local",
        "stripe1",
        "stripe4",
        "stripe16",
        "stripe-local4",
        "linear-local",
        "linear-cached",
        "host-read",
        "host-write",
        "host-cow",
        "host-anon",
        "delivered",
    ],
}


def extent(value):
    try:
        w, h = map(int, value.split("x"))
        if w <= 0 or h <= 0:
            raise ValueError
        return w, h
    except ValueError as error:
        raise argparse.ArgumentTypeError("use positive WIDTHxHEIGHT") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shaders", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--phase", choices=[*METHODS, "features", "guard"], default="contract")
    parser.add_argument("--size", type=extent, action="append")
    parser.add_argument("--gpu", action="append", default=[])
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--compiler", default="cc")
    parser.add_argument("--reuse-build", action="store_true")
    parser.add_argument("--loops", type=int)
    parser.add_argument("--rotations", type=int)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    repo = here.parent.parent
    out = args.output.resolve()
    out.mkdir(exist_ok=True, parents=True)
    if args.phase == "features":
        flags = shlex.split(
            subprocess.check_output(["pkg-config", "--cflags", "--libs", "vulkan"], text=True)
        )
        probe = out / "upload-features"
        subprocess.run(
            [
                executable(args.compiler),
                "-std=c23",
                "-O2",
                str(here / "upload-features.c"),
                "-o",
                str(probe),
                *flags,
            ],
            check=True,
        )
        with (out / "features.txt").open("w") as result:
            subprocess.run([str(probe)], stdout=result, check=True)
        return
    if not args.shaders:
        parser.error("--shaders is required for renderer operations")
    work = out / "upload-build"
    if not args.reuse_build:
        if work.exists():
            parser.error(f"build path already exists: {work}. Use --reuse-build or a fresh output.")
        build(
            work,
            repo,
            here / "upload-benchmark.c",
            repo,
            args.shaders.resolve(),
            True,
            executable(args.compiler),
        )
    env = os.environ.copy()
    if args.phase in ("contract", "guard"):
        env.update(GAYBAR_WALLPAPER_VALIDATION="1", VK_LAYER_VALIDATE_SYNC="1")
    if args.phase == "frames":
        env["UPLOAD_CONSUME"] = "1"
    if args.phase == "plain":
        env["UPLOAD_PLAIN"] = "1"
    prefix = ["taskset", "-c", str(args.cpu)] if args.cpu is not None else []
    methods = ["delivered"] if args.phase == "guard" else METHODS[args.phase]
    rotates = (
        args.rotations
        if args.rotations is not None
        else (1 if args.phase in ("contract", "guard") else len(methods) + 1)
    )
    loops = (
        args.loops if args.loops is not None else (2 if args.phase in ("frames", "contract") else 9)
    )
    if loops <= 0 or rotates <= 0:
        parser.error("loops and rotations must be positive")
    sizes = args.size or (
        [(321, 119), (1280, 720)]
        if args.phase in ("contract", "guard")
        else [(2560, 2880), (5120, 2880)]
    )
    cells = [(gpu, size) for gpu in (args.gpu or ["0", "1"]) for size in sizes]
    for width, height in sizes:
        for label in ("a", "b"):
            target = out / f"{label}-{width}x{height}.rgba"
            if not target.exists():
                with Image.open(here / "fixtures" / f"{label}.png") as image:
                    target.write_bytes(
                        image.convert("RGBA")
                        .resize((width, height), Image.Resampling.LANCZOS)
                        .tobytes()
                    )
            if target.stat().st_size != width * height * 4:
                raise ValueError(f"incomplete RGBA input: {target}")
    with (out / f"{args.phase}-commands.csv").open("w") as index:
        writer = csv.writer(index)
        writer.writerow(("rotation", "gpu", "width", "height", "method", "status", "output"))
        for rotation in range(rotates):
            for cell, (gpu, (w, h)) in enumerate(cells):
                order = methods[::-1] if rotation and rotation == rotates - 1 else methods
                offset = (cell + rotation) % len(order)
                for method in order[offset:] + order[:offset]:
                    stem = f"{args.phase}-{rotation}-{gpu}-{w}x{h}-{method}"
                    cmd = [
                        *prefix,
                        str(work / "app"),
                        gpu,
                        method,
                        str(w),
                        str(h),
                        str(out / f"a-{w}x{h}.rgba"),
                        str(out / f"b-{w}x{h}.rgba"),
                        str(loops),
                    ]
                    if args.phase == "guard":
                        cmd.append("wait-error")
                    elif args.phase == "contract":
                        cmd.append("fail-retry" if not method.startswith("host-") else "verify")
                    with (
                        (out / f"{stem}.csv").open("w") as data,
                        (out / f"{stem}.log").open("w") as log,
                    ):
                        result = subprocess.run(cmd, env=env, stdout=data, stderr=log)
                    if result.returncode:
                        declined = method in ("host-read", "host-cow", "host-write") and (
                            "vkAllocateMemory(host import)=-1000072003"
                            in (out / f"{stem}.log").read_text()
                        )
                        if not declined:
                            raise subprocess.CalledProcessError(result.returncode, cmd)
                    writer.writerow((rotation, gpu, w, h, method, result.returncode, stem))
                    index.flush()


if __name__ == "__main__":
    main()
