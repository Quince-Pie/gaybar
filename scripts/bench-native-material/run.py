"""Benchmark native bar material setup, compositor work and live pane changes."""

import argparse
import hashlib
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

SOURCE_DIR = Path(__file__).resolve().parent


def tool(name: str) -> str:
    executable = shutil.which(name)
    if not executable:
        raise ValueError(f"Missing executable {name!r}")
    return str(Path(executable).resolve())


def run(command: list, env=None):
    subprocess.run(list(map(str, command)), check=True, env=env)


def build(args, out):
    directory = out / "helpers"
    directory.mkdir(exist_ok=True)
    cc, scanner, pkgconfig = map(tool, (args.cc, args.scanner, args.pkg_config))
    protocols = ["wlr-layer-shell-unstable-v1", "xdg-shell", "presentation-time"]
    for name in protocols:
        xml = args.protocol_dir / (name + ".xml")
        if not xml.is_file():
            raise ValueError(f"Missing protocol XML {xml}")
        run([scanner, "client-header", xml, directory / (name + "-client.h")])
        run([scanner, "private-code", xml, directory / (name + ".c")])
    flags = shlex.split(
        subprocess.check_output(
            [pkgconfig, "--cflags", "--libs", "wayland-client"], text=True
        )
    )
    common = [cc, "-std=c23", "-O2", "-Wall", "-I", directory]
    run(
        [
            *common,
            "-shared",
            "-fPIC",
            SOURCE_DIR / "observe.c",
            "-ldl",
            "-pthread",
            *flags,
            "-o",
            directory / "observe.so",
        ]
    )
    run(
        [
            *common,
            SOURCE_DIR / "pulse.c",
            *[directory / (p + ".c") for p in protocols],
            *flags,
            "-o",
            directory / "pulse",
        ]
    )
    return directory, dict(
        cc=cc,
        scanner=scanner,
        pkg_config=pkgconfig,
        wayland_client=subprocess.check_output(
            [pkgconfig, "--modversion", "wayland-client"], text=True
        ).strip(),
    )


def cpu_set(text: str | None):
    allowed = sorted(os.sched_getaffinity(0))
    cpus = list(map(int, text.split(","))) if text else allowed[:4]
    if len(cpus) != 4 or len(set(cpus)) != 4 or not set(cpus) <= set(allowed):
        raise ValueError(
            f"Select four distinct available logical CPUs for BAR,NIRI,WESTON,DRIVER. Available: {allowed}"
        )
    return cpus


def file_id(path):
    with open(path, "rb") as binary:
        digest = hashlib.file_digest(binary, "sha256").hexdigest()
    return dict(path=path, sha256=digest)


def version(executable):
    proc = subprocess.run(
        [executable, "--version"], capture_output=True, text=True, timeout=5
    )
    return (proc.stdout + proc.stderr).strip()


def positive(text: str) -> int:
    number = int(text)
    if number < 1:
        raise argparse.ArgumentTypeError("must be positive")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--output", type=Path, required=True, help="new results directory"
    )
    parser.add_argument("--baseline", help="previous gaybar binary")
    parser.add_argument("--candidate", help="new gaybar binary")
    parser.add_argument("--niri", default="niri")
    parser.add_argument("--weston", default="weston")
    parser.add_argument("--taskset", default="taskset")
    parser.add_argument("--scanner", default="wayland-scanner")
    parser.add_argument("--cc", default=os.getenv("CC", "cc"))
    parser.add_argument("--pkg-config", default=os.getenv("PKG_CONFIG", "pkg-config"))
    parser.add_argument(
        "--protocol-dir",
        type=Path,
        default=Path.cwd() / "protocol",
        help="directory containing the repository Wayland XML",
    )
    parser.add_argument(
        "--cpus",
        metavar="BAR,NIRI,WESTON,DRIVER",
        help="defaults to four CPUs available to the caller",
    )
    parser.add_argument(
        "--dri-prime", help="set Mesa DRI_PRIME for the isolated compositors"
    )
    parser.add_argument(
        "--phase",
        nargs="+",
        choices=["startup", "wallpaper", "dynamic"],
        default=["startup", "wallpaper", "dynamic"],
    )
    parser.add_argument("--startup-blocks", type=positive, default=60)
    parser.add_argument("--wall-blocks", type=positive, default=10)
    parser.add_argument("--wall-frames", type=positive, default=36)
    parser.add_argument("--dynamic-blocks", type=positive, default=8)
    parser.add_argument("--dynamic-steps", type=positive, default=12)
    parser.add_argument(
        "--no-trace", action="store_true", help="skip separate request-count controls"
    )
    parser.add_argument(
        "--build-only",
        action="store_true",
        help="build the two probes without starting a compositor",
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("run the driver with Python assertions enabled")
    if not args.build_only and (not args.baseline or not args.candidate):
        parser.error("supply --baseline and --candidate")
    if not args.build_only and len(set(args.phase)) != len(args.phase):
        parser.error("--phase contains a duplicate")
    if not args.build_only and (args.wall_frames < 2 or args.dynamic_steps % 2):
        parser.error(
            "use at least two wallpaper frames and an even number of dynamic steps"
        )
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    phases = {
        "startup": (
            "startup.py",
            "start-sample",
            ["--blocks", str(args.startup_blocks)],
            [],
        ),
        "wallpaper": (
            "background.py",
            "wall-sample",
            ["--blocks", str(args.wall_blocks), "--frames", str(args.wall_frames)],
            ["--frames", "8"],
        ),
        "dynamic": (
            "dynamic.py",
            "dyn-sample",
            ["--blocks", str(args.dynamic_blocks), "--steps", str(args.dynamic_steps)],
            ["--steps", "4"],
        ),
    }
    if not args.build_only:
        destinations = [
            n for phase in args.phase for n in (phases[phase][1], phase + "-trace")
        ]
        destinations += ["metadata.json"]
        if any((out / n).exists() for n in destinations):
            parser.error("output already contains results; select a fresh directory")
    try:
        helpers, build_info = build(args, out)
        if args.build_only:
            return
        cpus = cpu_set(args.cpus)
        binaries = {
            name: tool(getattr(args, name))
            for name in ("baseline", "candidate", "niri", "weston", "taskset")
        }
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    meta = dict(
        kernel=platform.release(),
        architecture=platform.machine(),
        python=sys.version,
        cpus=dict(zip(("bar", "niri", "weston", "driver"), cpus)),
        binaries={k: file_id(v) for k, v in binaries.items()},
        versions={k: version(binaries[k]) for k in ("niri", "weston")},
        build=build_info,
        arguments=sys.argv[1:],
        dri_prime=args.dri_prime or os.environ.get("DRI_PRIME"),
    )
    (out / "metadata.json").write_text(
        json.dumps(meta, indent=2) + "\n", encoding="utf-8"
    )
    env = os.environ.copy()
    env.update(
        GB_BENCH_HELPERS=str(helpers),
        GB_BENCH_CPUS=",".join(map(str, cpus)),
        PYTHONDONTWRITEBYTECODE="1",
        OPENBLAS_NUM_THREADS="1",
    )
    env.update({f"GB_BENCH_{k.upper()}": v for k, v in binaries.items()})
    if args.dri_prime:
        env["DRI_PRIME"] = args.dri_prime
    os.sched_setaffinity(0, {cpus[-1]})
    for phase in args.phase:
        script, name, measure, trace = phases[phase]
        if not args.no_trace:
            run(
                [
                    sys.executable,
                    SOURCE_DIR / script,
                    out / (phase + "-trace"),
                    "--trace",
                    "--blocks",
                    "1",
                    *trace,
                ],
                env,
            )
        run([sys.executable, SOURCE_DIR / script, out / name, *measure], env)
    run([sys.executable, SOURCE_DIR / "report.py", out], env)


if __name__ == "__main__":
    main()
