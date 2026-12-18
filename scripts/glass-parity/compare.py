#!/usr/bin/env python3
"""Compare the bar renderers and optional niri GLES passes with macOS 27 AppKit frames."""

import argparse
import hashlib
import json
import os
import re
import shlex
import subprocess
import tempfile
from collections import Counter
from dataclasses import asdict, dataclass
from pathlib import Path


@dataclass(frozen=True, slots=True)
class Scene:
    # Match gb_material_kind. Modes 1, 2, 3 are hover, highlight and held click.
    kind: int
    tint: float = 0.5
    mode: int = 0
    gap: int = -1
    radius: int = 20
    scale: float = 1
    pattern: int = 0
    width: int = 144
    height: int = 40
    canvas: int = 68
    dx: float = 0
    dy: float = 0
    fx: float = 0.3
    fy: float = 0.35

    @property
    def origin(self) -> tuple[float, float]:
        return 160 - self.width / 2 + self.dx, (self.canvas - self.height) / 2 + self.dy

    @property
    def extent(self) -> tuple[int, int]:
        return int(320 * self.scale), int(self.canvas * self.scale)

    @property
    def source(self) -> str:
        w, h = self.extent
        return f"wall-{w}-{h}-{self.pattern}.rgba"

    def backdrop(self) -> bytes:
        w, h = self.extent
        data = bytearray()
        for y in range(h):
            for x in range(w):
                if self.pattern:
                    data.extend(
                        (
                            (3 * x + y) % 256,
                            (11 * y + x // 2) % 256,
                            (x // 12 % 2) * 255,
                            255,
                        )
                    )
                else:
                    i, j = x // 16, y // 16
                    data.extend(
                        (242, 242, 242, 255)
                        if (i + j) % 2
                        else (i * 37 % 255, j * 53 % 255, (i + j) * 29 % 255, 255)
                    )
        return bytes(data)


def scenes() -> list[Scene]:
    return [
        *(Scene(k, t) for k in range(1, 5) for t in (0, 0.5, 1)),
        *(Scene(k) for k in range(5, 9)),
        *(Scene(k, t, pattern=1) for k in (1, 2, 3, 4) for t in (0.25, 0.75, 0.95)),
        *(Scene(k, mode=m) for k in (1, 2) for m in (1, 2, 3)),
        *(Scene(k, gap=g) for k in (1, 3) for g in (6, 12, 20, 36)),
        *(Scene(k, radius=r) for k in (1, 3) for r in (0, 8)),
        *(Scene(k, scale=s) for s in (1.25, 1.5, 2) for k in (1, 2, 3, 4)),
        *(Scene(k, mode=m, scale=2) for k in (1, 2) for m in (1, 2, 3)),
        *(Scene(k, t, scale=2, pattern=1) for k in (5, 6, 7, 8) for t in (0, 1)),
        *(
            Scene(k, height=h, radius=h // 2, pattern=1)
            for k in (1, 2, 3, 4)
            for h in (24, 64)
        ),
        *(
            Scene(k, t, mode=m, width=w)
            for k in (1, 2)
            for m in (1, 3)
            for w, t in ((48, 0.5), (80, 0), (120, 0.5), (180, 1))
        ),
        # Wider size range. Exercise the dark slider's luma ramp and
        # the point at which the sharp base level can be elided.
        *(
            Scene(
                k, t, width=184, height=96, canvas=136, scale=1.25, radius=6, pattern=1
            )
            for k in (2, 6)
            for t in (0, 0.15, 0.5)
        ),
        *(
            Scene(k, width=320, height=136, canvas=136, scale=2, pattern=1)
            for k in (1, 2, 3, 4)
        ),
        *(
            Scene(
                k,
                width=191,
                height=31,
                radius=8,
                dx=-50.5,
                dy=2.5,
                scale=1.25,
                pattern=1,
            )
            for k in (1, 3, 5, 7)
        ),
        *(
            Scene(k, width=124, height=49, radius=0, dx=13.25, dy=2, pattern=1)
            for k in (1, 3)
        ),
        # SwiftUI rounds the button size independently of the origin.
        # Include the lift threshold, half-pixel ties and off-center clicks.
        *(
            Scene(k, mode=m, width=w, height=h, canvas=100, scale=s, fx=x, fy=y)
            for k in (1, 2)
            for m in (1, 3)
            for w, h, s, x, y in (
                (120, 40, 1.2, 0.3, 0.35),
                (144, 32, 1.2, 0.8, 0.62),
                (119, 36, 1.25, 0.15, 0.5),
                (149, 26, 1.25, 0.75, 0.66),
                (82, 27, 1.5, 0.67, 0.14),
                (121, 37, 1.5, 0.82, 0.5),
                (82, 27, 1.2, 0.31, 0.65),
            )
        ),
        # Inactive glass uses a byte capture with a small margin. Lifting
        # the control can change the boundary of the reduced image.
        *(
            Scene(k, mode=m, width=w, height=h, canvas=100, scale=s, fx=0.31, fy=0.65)
            for k in (5, 6)
            for s in (1, 2)
            for w, h in ((144, 40), (80, 32), (120, 40))
            for m in (1, 3)
        ),
    ]


def manifest(out: Path) -> str:
    """Bind each captured frame to its scene and the exact synthetic backdrop."""

    def digest(name: str) -> str:
        return hashlib.sha256((out / name).read_bytes()).hexdigest()

    records = [
        {
            **asdict(s),
            "wall": digest(s.source),
            "capture": digest(f"apple-{i}.bgra"),
            "early": digest(f"apple-early-{i}.bgra"),
        }
        for i, s in enumerate(scenes())
    ]
    return json.dumps(records, indent=2) + "\n"


def capture(host: str, out: Path) -> None:
    """Run only the synthetic probe on the Mac, in a fresh private directory."""
    ssh = ["ssh", "-T", "-o", "BatchMode=yes", "--", host]
    tmp = subprocess.check_output(
        [*ssh, "mktemp -d /tmp/gaybar-glass.XXXXXXXX"], text=True
    ).strip()
    if not re.fullmatch(r"/tmp/gaybar-glass\.[A-Za-z0-9]{8}", tmp):
        raise ValueError("unexpected remote temporary directory")
    try:
        walls = {s.source for s in scenes()}
        source = Path(__file__).with_name("Reference.m")
        subprocess.run(
            [
                "scp",
                "-q",
                "--",
                source,
                *(out / name for name in sorted(walls)),
                f"{host}:{tmp}/",
            ],
            check=True,
        )
        commands = [
            "set -eu",
            f"cd {tmp}",
            "mkdir results",
            "sw_vers > results/system.txt",
            "sysctl -n machdep.cpu.brand_string >> results/system.txt",
            (
                "plutil -extract CFBundleVersion raw -o - "
                "/System/Library/Frameworks/QuartzCore.framework/Resources/Info.plist >> results/system.txt"
            ),
            (
                "xcrun clang -O2 -fobjc-arc -framework AppKit -framework QuartzCore "
                "-framework Metal Reference.m -o reference"
            ),
        ]
        for i, s in enumerate(scenes()):
            args = [
                "./reference",
                s.kind,
                s.mode,
                s.scale,
                s.gap,
                s.radius,
                s.source,
                f"results/{i}.bgra",
                s.width,
                s.height,
                s.canvas,
                *s.origin,
                s.fx,
                s.fy,
                "-NSGlassTintAmount",
                s.tint,
            ]
            commands.append(shlex.join(map(str, args)))
        subprocess.run(
            [*ssh, "/bin/bash -s"], input="\n".join(commands), text=True, check=True
        )
        with tempfile.TemporaryDirectory(dir=out) as staging:
            subprocess.run(
                ["scp", "-qr", "--", f"{host}:{tmp}/results", staging], check=True
            )
            incoming = Path(staging) / "results"
            for i, s in enumerate(scenes()):
                w, h = s.extent
                for phase, suffix in (("early-", ".early"), ("", "")):
                    frame = (incoming / f"{i}.bgra{suffix}").read_bytes()
                    if len(frame) != w * h * 4 or any(a != 255 for a in frame[3::4]):
                        raise ValueError(f"invalid captured frame {i}")
                    # CARenderer uses the lower-left origin of the AppKit window.
                    rows = [frame[y * w * 4 : (y + 1) * w * 4] for y in range(h)]
                    (out / f"apple-{phase}{i}.bgra").write_bytes(
                        b"".join(reversed(rows))
                    )
            (incoming / "system.txt").replace(out / "system.txt")
            (out / "manifest.json").write_text(manifest(out), encoding="ascii")
    finally:
        subprocess.run([*ssh, f"rm -rf -- {tmp}"], check=True)


POINTS = [
    (87, 34),
    (88, 34),
    (89, 34),
    (99, 16),
    (109, 14),
    (122, 15),
    (132, 19),
    (105, 28),
    (132, 28),
    (157, 34),
    (160, 34),
    (160, 27),
    (162, 18),
    (182, 41),
    (217, 34),
    (224, 49),
    (145, 53),
    (133, 58),
    (159, 62),
    (233, 34),
]


def write_samples(out: Path, target: Path) -> None:
    """Freeze sparse RGB samples for the zero-argument Linux test suites."""
    lines = [
        "// Generated by scripts/glass-parity/compare.py from offscreen AppKit frames.",
        "// clang-format off",
        "static constexpr int glass_points[][2] = {",
    ]
    lines += [f"    {{{x}, {y}}}," for x, y in POINTS]
    lines += ["};", "static constexpr glass_reference glass_references[] = {"]
    for i, s in enumerate(scenes()):
        x0, y0 = s.origin
        fields = (
            f"{s.kind}, {round(s.tint * 100)}, {s.mode}, {s.gap}, {s.radius}, "
            f"{int(s.scale * 120)}, {s.pattern}, {s.width}, {s.height}, {s.canvas}, "
            f"{x0:g}, {y0:g}, {s.fx:g}, {s.fy:g}"
        )
        lines.append(f"    {{{fields}, {{{{")
        w, _ = s.extent
        for phase in ("early-", ""):
            frame = (out / f"apple-{phase}{i}.bgra").read_bytes()
            colors = []
            for x, y in POINTS:
                pos = 4 * (int(y * s.scale) * w + int(x * s.scale))
                colors.append(f"0x{int.from_bytes(frame[pos : pos + 3], 'little'):06x}")
            if not phase:
                lines.append("    }, {")
            for first in range(0, len(colors), 5):
                lines.append("        " + ", ".join(colors[first : first + 5]) + ",")
        lines.append("    }}},")
    lines += ["};", "// clang-format on", ""]
    target.write_text("\n".join(lines), encoding="ascii")


def metrics(hist: Counter[int]) -> dict[str, float]:
    count = hist.total()
    cumulative = 0
    p99 = 0
    for code, number in sorted(hist.items()):
        cumulative += number
        if cumulative * 100 >= count * 99:
            p99 = code
            break
    return {
        "channels": count,
        "mae": sum(k * v for k, v in hist.items()) / count,
        "p99": p99,
        "max": max(hist),
    }


def compare(out: Path, engine: str, phase: str) -> bool:
    prefix = f"{engine}-{phase}" if phase else engine
    oracle = f"apple-{phase}" if phase else "apple"
    summaries = []
    aggregate: dict[str, Counter[int]] = {}
    success = True
    for i, s in enumerate(scenes()):
        w, h = s.extent
        ref = (out / f"{oracle}-{i}.bgra").read_bytes()
        got = (out / f"{prefix}-{i}.bgra").read_bytes()
        wall = (out / s.source).read_bytes()
        if len(ref) != len(got) or len(got) != w * h * 4:
            raise ValueError(f"frame {i} has the wrong extent")
        category = ("static", "hover", "highlight", "held")[s.mode]
        hist: Counter[int] = Counter()
        for pos in range(0, len(got), 4):
            a = got[pos + 3]
            # Exclude only texels unchanged in both images, without diluting
            # errors by the unused canvas. Recompose the transparent bar.
            if a == 0 and ref[pos : pos + 3] == wall[pos : pos + 3][::-1]:
                continue
            for channel in range(3):
                background = wall[pos + 2 - channel]
                composed = min(
                    255, got[pos + channel] + (background * (255 - a) + 127) // 255
                )
                hist[abs(ref[pos + channel] - composed)] += 1
        if not hist:
            raise ValueError(f"empty material comparison for frame {i}")
        data = metrics(hist)
        summaries.append({"case": i, "category": category, **data})
        aggregate.setdefault(category, Counter()).update(hist)
        print(
            f"{prefix:15} {i:2} {category:10} mean {data['mae']:.3f} "
            f"p99 {data['p99']:2} max {data['max']:3}"
        )
        # Test every frame. A small broken corner or a missing button light
        # should fail even when the rest of the corpus has negligible error.
        mean_limit, p99_limit, peak_limit = (1, 4, 10) if s.mode == 3 else (0.55, 3, 6)
        if (
            data["mae"] > mean_limit
            or data["p99"] > p99_limit
            or data["max"] > peak_limit
        ):
            success = False
    report = {category: metrics(hist) for category, hist in aggregate.items()}
    (out / f"{prefix}.json").write_text(
        json.dumps({"summary": report, "frames": summaries}, indent=2) + "\n",
        encoding="utf-8",
    )
    print(prefix, report)
    return success


def replay(out: Path, tools: Path, engine: str, *extra: Path) -> bool:
    """Reject an incomplete replay even when older results are present."""
    with tempfile.TemporaryDirectory(dir=out) as staging:
        current = Path(staging)
        if engine == "niri":
            subprocess.run(
                [
                    tools,
                    "--ignored",
                    "--exact",
                    "render_helpers::live_glass::replay::egl_replay",
                ],
                env=os.environ | {"GAYBAR_GLASS_FRAMES": str(current)},
                check=True,
            )
        else:
            subprocess.run(
                [tools / f"glass-{engine}", "--glass-frames", current, *extra],
                check=True,
            )
        frames = []
        for i, scene in enumerate(scenes()):
            w, h = scene.extent
            for phase in ("early-", ""):
                frame = current / f"{engine}-{phase}{i}.bgra"
                if not frame.is_file() or frame.stat().st_size != w * h * 4:
                    raise ValueError(f"missing or incomplete render of {frame.name}")
                frames.append(frame)
        for frame in frames:
            frame.replace(out / frame.name)
    ok = compare(out, engine, "early")
    return compare(out, engine, "") and ok


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, suggest_on_error=True)
    parser.add_argument(
        "directory",
        type=Path,
        help="private working directory for raw frames and reports",
    )
    parser.add_argument("--mac", help="SSH destination for fresh AppKit captures")
    parser.add_argument(
        "--write-samples", type=Path, help="regenerate tests/glass_samples.h"
    )
    parser.add_argument(
        "--bin", type=Path, help="bin directory from the glass-parity Nix package"
    )
    parser.add_argument("--gpu", type=Path, help="also replay on this DRM render node")
    parser.add_argument(
        "--niri-tests", type=Path, help="niri-glass-tests from niri-glass^glassTests"
    )
    args = parser.parse_args()
    if args.gpu and not args.bin:
        parser.error("--gpu requires --bin")
    if not (args.mac or args.bin or args.write_samples or args.niri_tests):
        parser.error("choose --mac, --bin, --niri-tests or --write-samples")
    out = args.directory.resolve()
    out.mkdir(parents=True, exist_ok=True)
    generated: set[str] = set()
    for scene in scenes():
        if scene.source not in generated:
            (out / scene.source).write_bytes(scene.backdrop())
            generated.add(scene.source)
    if args.mac:
        capture(args.mac, out)
    elif (out / "manifest.json").read_text(encoding="ascii") != manifest(out):
        raise SystemExit(
            "Scene or capture mismatch. Recreate the directory with --mac."
        )
    if args.write_samples:
        write_samples(out, args.write_samples)
    ok = True
    if args.bin:
        tools = args.bin.resolve()
        ok = replay(out, tools, "software")
        if args.gpu:
            ok &= replay(out, tools, "graphite", args.gpu)
    if args.niri_tests:
        ok &= replay(out, args.niri_tests.resolve(), "niri")
    if not ok:
        raise SystemExit("A frame exceeded the comparison limits.")


if __name__ == "__main__":
    main()
