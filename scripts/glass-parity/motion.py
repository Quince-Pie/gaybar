#!/usr/bin/env python3
"""Replay Gaybar wallpaper frames against a real SwiftUI materialize transition."""

import argparse
import hashlib
import json
import math
import re
import shlex
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path

import numpy as np

W, H = 320, 192
ROOT = Path(__file__).resolve().parent


@dataclass(frozen=True, slots=True)
class Sequence:
    motion: str
    style: str
    scale: float
    amount: float
    steps: int = 16
    duration_ms: int = 2400
    x: float = 0.5
    y: float = 0.5
    direction: int = 1

    def pose(self, progress: float) -> tuple[float, float, float, float]:
        """The application's path in points. SwiftUI supplies the optical state."""
        width, height = W / self.scale, H / self.scale
        x, y = self.x * width, self.y * height
        u = min(1.0, progress / 0.92)
        travel = min(1.0, u**3 * (10 + u * (6 * u - 15)))
        far_y = max(y, height - y)
        if self.motion == "lens":
            length = math.hypot(max(x, width - x), far_y)
            pixels = math.floor(math.ceil(length * self.scale + 1) * travel + 0.5)
        else:
            length = math.hypot(width, height)
            pixels = math.ceil(length * self.scale + 1)
            start = x if self.direction > 0 else width - x
            guard = (9 if self.style.startswith("clear") else 65) + 2 / self.scale
            left = -start - pixels / self.scale - guard
            right = width - start - math.sqrt(length**2 - far_y**2)
            x += self.direction * (left + (right - left) * travel)
        duration = max(1600, self.duration_ms)
        now = progress * duration
        # A negative argument asks SwiftUI to remove a mounted glass element.
        removal = now - (duration - 800)
        elapsed = -removal if removal > 0 else now
        return 2 * pixels / self.scale, elapsed / 1000, x, y


SEQUENCES = (
    Sequence("sweep", "clear", 1, 0.5, 60),
    Sequence("lens", "regular-dark-tint", 1, 0.5, 60),
    Sequence("sweep", "regular", 1.25, 1, x=0.32, y=0.61, direction=-1),
    Sequence("lens", "clear", 2, 0.5, x=0.32, y=0.42),
    Sequence("sweep", "clear-dark", 1.25, 0.5, x=0.37, y=0.68, direction=-1),
    Sequence("lens", "regular", 1.25, 0.3, duration_ms=600),
    Sequence("sweep", "clear-tint", 1.25, 0),
    Sequence("lens", "clear-dark-tint", 2, 0.9),
    Sequence("sweep", "regular-dark-tint", 2, 0.3),
    Sequence("lens", "clear-dark", 1, 0, duration_ms=1100),
    Sequence("sweep", "clear", 1, 0, 24, duration_ms=4800),
    Sequence("lens", "regular-dark", 1, 0.25, 24, duration_ms=4800),
)


def cases():
    for seq_id, seq in enumerate(SEQUENCES):
        for i in range(seq.steps + 1):
            yield f"{seq_id}-{i}", seq, i / seq.steps


def samples():
    for name, seq, p in cases():
        yield name, seq, p
        if p == (0.25 if seq.motion == "lens" else 0.5):
            yield name + "-held", seq, p


def inputs(out: Path) -> None:
    y, x = np.indices((H, W))
    for name, seed in [("a", 17), ("b", 122)]:
        channels = [
            (x // 16 * 13 + y // 16 * 3 + seed) % 256,
            (x // 12 * 5 + y // 8 * 9 + seed * 2) % 256,
            (x // 8 * 7 + y // 10 * 23 + seed) % 256,
            np.full(x.shape, 255),
        ]
        np.stack(channels, axis=2).astype("uint8").tofile(out / f"{name}.rgba")


def capture(host: str, out: Path) -> None:
    ssh = ["ssh", "-T", "-o", "BatchMode=yes", "--", host]
    tmp = subprocess.check_output(
        [*ssh, "mktemp -d /tmp/gaybar-motion.XXXXXXXX"], text=True
    ).strip()
    if not re.fullmatch(r"/tmp/gaybar-motion\.[a-zA-Z0-9]+", tmp):
        raise ValueError("Unexpected Mac staging directory")
    try:
        source = [ROOT / f for f in ("Motion.swift", "Motion.h", "Reference.m")]
        subprocess.run(
            [
                "scp",
                "-q",
                "--",
                *source,
                out / "a.rgba",
                out / "b.rgba",
                f"{host}:{tmp}/",
            ],
            check=True,
        )
        commands = [
            "set -eu",
            f"cd {tmp}",
            "mkdir results",
            "sw_vers > results/system.txt",
            "swiftc --version >> results/system.txt",
            "sysctl -n machdep.cpu.brand_string >> results/system.txt",
            "/usr/libexec/PlistBuddy -c 'Print CFBundleVersion' /System/Library/Frameworks/QuartzCore.framework/Resources/Info.plist >> results/system.txt",
            "clang -DGB_MOTION_REFERENCE -fobjc-arc -O2 -c Reference.m",
            "swiftc -parse-as-library -O -import-objc-header Motion.h Motion.swift Reference.o -framework AppKit -framework Metal -framework QuartzCore -framework SwiftUI -o motion",
        ]
        for name, seq, p in cases():
            d, elapsed, x, y = seq.pose(p)
            if p == 0 or p == 1 or not d:
                continue
            args = [
                "./motion",
                seq.style,
                W,
                H,
                seq.scale,
                d,
                elapsed,
                x,
                y,
                f"results/{name}",
                "-NSGlassTintAmount",
                float(seq.amount),
            ]
            commands.append(shlex.join(map(str, args)))
        subprocess.run(
            [*ssh, "/bin/bash -s"],
            input="\n".join(commands) + "\n",
            text=True,
            check=True,
        )
        subprocess.run(["scp", "-qr", "--", f"{host}:{tmp}/results", out], check=True)
    finally:
        subprocess.run([*ssh, f"rm -r -- {tmp}"], check=True)


def run_frames(binary: Path, out: Path, device: str) -> dict[str, list[float]]:
    batch = ""
    for seq in SEQUENCES:
        values = (
            seq.steps,
            seq.duration_ms,
            int("clear" in seq.style),
            int("dark" in seq.style),
            int("tint" in seq.style),
            int(seq.motion == "lens"),
            seq.scale,
            seq.amount,
            seq.x,
            seq.y,
            seq.direction,
        )
        batch += " ".join(map(str, values)) + "\n"
    poses = subprocess.check_output(
        [binary.resolve(), device, "--motion"], input=batch, cwd=out, text=True
    )
    result = {}
    for row in poses.splitlines():
        name, *values = row.split()
        result[name] = list(map(float, values))
    if set(result) != {name for name, _, _ in samples()}:
        raise ValueError("Incomplete Vulkan frame list")
    return result


def manifest(out: Path) -> dict:
    """Bind a replay to its native renderer, exact poses, fixtures and raw results."""
    paths = [ROOT / f for f in ("Motion.swift", "Motion.h", "Reference.m")]
    files = [out / f for f in ("a.rgba", "b.rgba", "results/system.txt")]
    timeline = []
    for name, seq, p in cases():
        diameter, elapsed, x, y = seq.pose(p)
        timeline.append(
            [name, seq.style, seq.scale, seq.amount, diameter, elapsed, x, y]
        )
        if 0 < p < 1 and diameter:
            files.extend(
                out / "results" / (name + ext) for ext in ("", ".early", ".json")
            )
    return {
        "native": {
            path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in paths
        },
        "timeline": timeline,
        "sha256": {
            str(path.relative_to(out)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in files
        },
    }


def check_packet(name: str, native: dict, scale: float, packet: list[float]) -> None:
    """Compare actual submitted shader operands in their destination precision."""
    (
        rate,
        face,
        inner,
        inverse,
        radius,
        luma,
        first,
        second,
        third,
        fill,
        lighten,
        darken,
        lod,
    ) = packet

    def check(field: str, got: float, expected: float, *, half: bool = False) -> None:
        # The GPU packet stores adjacent differences and reciprocals as half.
        # Bound the final quantization separately from float input arithmetic.
        limit = 2e-6 * max(1.0, abs(expected))
        if half:
            limit += 0.5 * float(np.spacing(np.float16(abs(expected))))
        if not abs(got - expected) <= limit:
            raise ValueError(f"{name} {field} got {got}, expected {expected}")

    check("face", face, native["FaceOpacity"])
    check("inner", inner, native["InnerRefractionAmount"], half=True)
    check("height reciprocal", inverse, 1 / native["InnerRefractionHeight"], half=True)
    check("blur radius", radius, native["BlurRadius"] * rate * scale * 1.6)
    check("luma complement", luma, 1 - native["FaceColorMatrixMaxLumaSDR"])
    a, b, c = (native[f"BlurOpacity{i}"] for i in range(3))
    check("blur 0", first, a, half=True)
    check("blur 0-1", second, a - b, half=True)
    check("blur 1-2", third, b - c, half=True)
    check("fill", fill, native["BlurFillNormalOpacity"], half=True)
    check("lighten", lighten, native["BlurFillLightenOpacity"], half=True)
    check("darken", darken, native["BlurFillDarkenOpacity"], half=True)
    pixels = native["BlurFillBlurRadius"] * rate * scale * 1.6
    level = math.log2(pixels if pixels >= 2 else 1 + pixels / 2)
    check("fill mip", lod, math.floor(float(np.float16(level)) * 64) / 64)


def metrics(hist: np.ndarray) -> dict:
    n = int(hist.sum())
    return {
        "channels": n,
        "exact": int(hist[0]),
        "mae": float(hist @ np.arange(256)) / n if n else 0.0,
        "p99": int(np.searchsorted(hist.cumsum(), math.ceil(0.99 * n))),
        "max": int(np.flatnonzero(hist)[-1]) if n else 0,
    }


def read_frame(path: Path) -> np.ndarray:
    return np.fromfile(path, dtype=np.uint8).reshape(H, W, 4)


def compare(out: Path, work: Path, poses: dict[str, list[float]], exact: bool) -> dict:
    a, b = [read_frame(out / f"{key}.rgba")[:, :, [2, 1, 0, 3]] for key in ("a", "b")]
    totals = np.zeros(256, dtype=np.int64)
    all_pixels = np.zeros_like(totals)
    frames = []
    failures = []
    packets = native_count = 0
    for name, seq, p in samples():
        nominal, _, cx, cy = seq.pose(p)
        x, y, diameter, presence, scale, cached, unmasked_ring, *packet = poses[name]
        held = name.endswith("-held")
        retained = held and seq.motion == "lens"
        if bool(cached) != retained:
            raise ValueError(f"{name} unexpected distance-field cache state")
        if not (
            math.isclose(cx, x, abs_tol=1e-9) and math.isclose(cy, y, abs_tol=1e-9)
        ):
            raise ValueError(f"{name} wrong reveal center")
        got = read_frame(work / f"{name}.bgra")
        plain = p in (0, 1) or nominal == 0
        if plain:
            ref = b if p == 1 else a
            if packet or not np.array_equal(got, ref):
                raise ValueError(f"{name} plain wallpaper differs")
        else:
            native_count += int(not held)
            src = out / "results" / name.removesuffix("-held")
            native = json.loads(src.with_suffix(".json").read_text())
            ring = seq.style.startswith("regular") and native["RingShadowMask"] < 1
            if bool(unmasked_ring) != ring:
                raise ValueError(f"{name} ring shadow bounds differ")
            if not (
                math.isclose(native["diameter"], diameter, abs_tol=1e-6)
                and math.isclose(native["opacity"], presence, abs_tol=1e-7)
            ):
                raise ValueError(f"{name} material geometry or opacity differs")
            # Completely clipped frames can omit capture. An empty backdrop
            # can also use a cleared, unit-scale filter surface.
            if scale and scale != native["scale"]:
                raise ValueError(f"{name} wrong backdrop scale")
            if packet:
                check_packet(name, native, seq.scale, packet)
                packets += 1
            ref = read_frame(src if retained else src.with_suffix(".early"))[::-1]
        if not np.array_equal(got[:, :, 3], ref[:, :, 3]):
            raise ValueError(f"{name} alpha differs")
        diff = np.abs(got[:, :, :3].astype(np.int16) - ref[:, :, :3])
        # Skip only pixels that agree exactly AND are bare wallpaper.
        # A missing effect, a shifted reveal or any other mismatch still counts.
        active = (diff != 0).any(axis=2) | (
            (ref != a).any(axis=2) & (ref != b).any(axis=2)
        )
        hist = np.bincount(diff[active].ravel(), minlength=256)
        totals += hist
        all_pixels += np.bincount(diff.ravel(), minlength=256)
        data = metrics(hist)
        frames.append({"name": name, "cached": bool(cached), **data})
        if (
            data["mae"] > 0.55
            or data["p99"] > 3
            or data["max"] > 10
            or (exact and data["max"])
        ):
            failures.append(name)
    if not packets or not totals.sum():
        raise ValueError("No visible glass")
    return {
        "native_frames": native_count,
        "packets": packets,
        "all": metrics(all_pixels),
        "material": metrics(totals),
        "failures": failures,
        "frames": frames,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "directory", type=Path, help="private capture and report directory"
    )
    parser.add_argument(
        "--mac", help="SSH destination to capture new references in a fresh directory"
    )
    parser.add_argument(
        "--bin", type=Path, help="bin directory from the glass-parity Nix package"
    )
    parser.add_argument(
        "--device", choices=("integrated", "discrete"), default="discrete"
    )
    parser.add_argument(
        "--exact", action="store_true", help="fail on a single differing channel"
    )
    args = parser.parse_args()
    if not (args.mac or args.bin):
        parser.error("choose --mac, --bin, or both")
    out = args.directory.resolve()
    index = out / "motion.json"
    if args.mac:
        out.mkdir(parents=True, exist_ok=True, mode=0o700)
        if any(out.iterdir()):
            parser.error("capture needs an empty directory")
        inputs(out)
        capture(args.mac, out)
        index.write_text(json.dumps(manifest(out), indent=2) + "\n")
    if args.bin:
        if json.loads(index.read_text()) != manifest(out):
            raise ValueError("Motion inputs, harness or reference frames changed")
        with tempfile.TemporaryDirectory(dir=out) as tmp:
            work = Path(tmp)
            inputs(work)
            for filename in ("a.rgba", "b.rgba"):
                if (work / filename).read_bytes() != (out / filename).read_bytes():
                    raise ValueError("Fixture generator changed")
            binary = args.bin / "glass-wallpaper"
            poses = run_frames(binary, work, args.device)
            report = compare(out, work, poses, args.exact)
        target = out / f"motion-{args.device}.json"
        target.write_text(json.dumps(report, indent=2) + "\n")
        print((out / "results/system.txt").read_text().strip())
        print(
            args.device,
            len(report["frames"]),
            "frames",
            report["native_frames"],
            "native",
            report["packets"],
            "packed materials",
            report["material"],
        )
        if report["failures"]:
            raise SystemExit(
                f"{len(report['failures'])} differing frames, see {target}"
            )


if __name__ == "__main__":
    main()
