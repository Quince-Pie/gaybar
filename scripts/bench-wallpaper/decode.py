#!/usr/bin/env python3
"""Measure complete linear-light decodes, validate all bytes, and compare concurrent output policies."""

import argparse
from hashlib import file_digest
import json
from pathlib import Path
import shlex
import statistics
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--first", type=Path, required=True, help="first opaque input image")
    p.add_argument(
        "--second", type=Path, required=True, help="second opaque input image"
    )
    p.add_argument("--output", type=Path, required=True, help="new directory")
    p.add_argument("--cpu", help="taskset CPU list")
    p.add_argument("--threads", type=int, nargs="+", default=[1, 4])
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument(
        "--compare", choices=["single", "simultaneous", "source"], default="single"
    )
    p.add_argument(
        "--extents",
        nargs=2,
        default=["2560x2880", "5120x2880"],
        metavar=("FIRST", "SECOND"),
    )
    p.add_argument("--cc", default="gcc")
    args = p.parse_args()
    if args.repeat < 1 or any(n < 1 for n in args.threads):
        p.error("repeat and threads must be positive")
    extent = [tuple(int(i) for i in x.lower().split("x")) for x in args.extents]
    if any(len(e) != 2 or min(e) < 1 for e in extent):
        p.error("extents must be WIDTHxHEIGHT")
    a, b = args.first.resolve(), args.second.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True)
    flags = shlex.split(
        subprocess.check_output(["pkg-config", "--cflags", "--libs", "vips"], text=True)
    )
    subprocess.run(
        [
            args.cc,
            "-std=c23",
            "-O3",
            "-UNDEBUG",
            Path(__file__).with_name("decoder.c"),
            *flags,
            "-pthread",
            "-o",
            out / "decode",
        ],
        check=True,
    )
    if args.compare != "simultaneous":
        cases = {
            "first-portrait": [(a, extent[0])],
            "first-wide": [(a, extent[1])],
            "second-portrait": [(b, extent[0])],
            "second-wide": [(b, extent[1])],
        }
        if args.compare == "source":
            modes = [(mode, n) for n in args.threads for mode in ("direct", "full")]
        else:
            modes = [("serial", 1)] + [("direct", n) for n in args.threads]
    else:
        cases = {
            "first-wide": [(a, extent[1])],
            "second-wide": [(b, extent[1])],
            "same-inputs": [(a, extent[0]), (a, extent[1])],
            "different-inputs": [(b, extent[0]), (a, extent[1])],
        }
        modes = [("direct", n) for n in args.threads]
    outputs = {}
    references = {}
    for rep in range(args.repeat):
        for index, (name, items) in enumerate(cases.items()):
            order = modes[rep % len(modes) :] + modes[: rep % len(modes)]
            if index % 2:
                order = order[::-1]
            for mode, workers in order:
                prefix = ["taskset", "-c", args.cpu] if args.cpu else []
                command = prefix + [str(out / "decode"), str(workers), mode]
                destinations = []
                for i, (source, (w, h)) in enumerate(items):
                    path = out / f"output-{i}.rgba"
                    destinations.append(path)
                    command += [str(source), str(w), str(h), str(path)]
                data = json.loads(
                    subprocess.check_output(command, text=True, timeout=120)
                )
                for path, (source, sz) in zip(destinations, items, strict=True):
                    with path.open("rb") as f:
                        digest = file_digest(f, "sha256").hexdigest()
                    key = f"{source}/{sz[0]}x{sz[1]}"
                    if references.setdefault(key, digest) != digest:
                        raise RuntimeError(
                            f"RGBA changed for {key} with {mode}, {workers} workers"
                        )
                    path.unlink()
                record = outputs.setdefault(
                    f"{name}/{mode}-{workers}", {"command": command, "trials": []}
                )
                record["trials"].append(data)
                for metric in ("wall_ms", "cpu_ms", "rss_kib"):
                    record["median_" + metric] = statistics.median(
                        t[metric] for t in record["trials"]
                    )
                (out / "summary.json").write_text(
                    json.dumps(
                        {"input_output_hashes": references, "measurements": outputs},
                        indent=2,
                    )
                    + "\n"
                )
                print(
                    name,
                    mode,
                    workers,
                    round(data["wall_ms"], 2),
                    round(data["cpu_ms"], 2),
                    data["rss_kib"],
                    flush=True,
                )


if __name__ == "__main__":
    main()
