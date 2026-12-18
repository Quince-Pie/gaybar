#!/usr/bin/env python3
"""Compare the native fixed-crop implementation and bounded-memory sinks at identical image quality."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import random
import statistics
import subprocess
from PIL import Image


def run(exe, out, source, extent, crop, variant, workers, cpu=None):
    path = out / "sink.rgba"
    path.unlink(missing_ok=True)
    cmd = (["taskset", "-c", cpu] if cpu else []) + [
        str(exe),
        str(workers),
        variant,
        str(source),
        *map(str, extent),
        str(path),
    ]
    result = subprocess.run(
        cmd,
        env=os.environ | dict(FIXED_CROP=crop),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=120,
    )
    digest = None
    value = None
    if result.returncode == 0:
        value = json.loads(result.stdout)
        with path.open("rb") as f:
            digest = hashlib.file_digest(f, "sha256").hexdigest()
    path.unlink(missing_ok=True)
    return (
        result.returncode,
        digest,
        value,
        result.stderr.decode(errors="replace")[-500:],
    )


def controls(exe, out, images):
    tall = out / "portrait.jpg"
    w, h = 197, 4093
    image = Image.frombytes("RGB", (w, h), random.Random(5054).randbytes(w * h * 3))
    image.save(tall, quality=89)
    corrupt = out / "incomplete.jpg"
    encoded = tall.read_bytes()
    corrupt.write_bytes(encoded[: len(encoded) * 2 // 3])
    stacked = out / "stacked.v"
    subprocess.run([exe, "--stack", images / "rgb.png", stacked], check=True)
    files = [(tall, (199, 65)), (stacked, (129, 71)), (stacked, (55, 111))]
    names = [
        "orientation.png",
        "tagged.png",
        "visible-hidden.png",
        "grey16-checker.png",
        "linear-tag.png",
        "lossless-webp.webp",
        "stripes.svg",
        "rgb.png",
    ]
    for name in names:
        files.append((images / name, (129, 71)))
        files.append((images / name, (55, 111)))
    cases = []
    for source, extent in files:
        for crop in ("low", "centre", "high"):
            digests = {}
            for kind in ("full", "stream", "disc", "lazy", "rgb", "compact", "inplace"):
                rc, digest, val, err = run(exe, out, source, extent, crop, kind, 3)
                assert rc == 0, (str(source), extent, crop, kind, err)
                digests[kind] = digest
            assert len(set(digests.values())) == 1, (str(source), extent, crop, digests)
            cases.append(
                dict(
                    source=source.name, extent=extent, crop=crop, sha256=digests["full"]
                )
            )
    corrupt_results = {}
    for crop in ("low", "centre", "high"):
        by = {}
        for kind in ("full", "stream", "disc", "lazy", "rgb", "compact", "inplace"):
            rc, digest, val, err = run(exe, out, corrupt, (199, 65), crop, kind, 3)
            by[kind] = rc
        assert (
            by["full"]
            and by["stream"]
            and by["disc"]
            and by["rgb"]
            and by["compact"]
            and by["inplace"]
        ), by
        corrupt_results[crop] = by
    data = dict(same_pixels=cases, truncated_tail_exit=corrupt_results)
    print(
        f"{len(cases)} crops identical for all implementations; malformed-tail exit statuses {corrupt_results}"
    )
    return data


def timed(exe, out, first, second, cpu, repeats, sizes, workers, variants):
    sources = [first.resolve(), second.resolve()]
    groups = {}
    hashes = {}
    records = []
    for rep in range(repeats):
        for si, source in enumerate(sources):
            for ei, extent in enumerate(sizes):
                pos = (rep + si + ei) % len(variants)
                modes = variants[pos:] + variants[:pos]
                if (ei + si) % 2:
                    modes.reverse()
                for variant in modes:
                    rc, digest, stats, err = run(
                        exe, out, source, extent, "centre", variant, workers, cpu
                    )
                    assert not rc, (variant, source, extent, err)
                    key = f"{source.name}/{extent[0]}x{extent[1]}"
                    assert hashes.setdefault(key, digest) == digest
                    times = groups.setdefault(key, {}).setdefault(variant, [])
                    times.append(stats)
                    records.append(
                        dict(
                            source=str(source),
                            size=extent,
                            kind=variant,
                            rep=rep,
                            data=stats,
                        )
                    )
    summary = {}

    def stats(vals):
        return dict(
            p50=statistics.median(vals),
            p95=sorted(vals)[math.ceil(0.95 * len(vals)) - 1],
        )

    for case, variants in groups.items():
        summary[case] = {}
        for variant, items in variants.items():
            summary[case][variant] = dict(
                wall_ms=stats([x["wall_ms"] for x in items]),
                cpu_ms=stats([x["cpu_ms"] for x in items]),
                peak_MiB=stats([x["rss_kib"] / 1024 for x in items]),
                construction_ms=stats([x["jobs"][0]["construct_ms"] for x in items]),
                evaluation_ms=stats([x["jobs"][0]["evaluate_ms"] for x in items]),
            )
    print(json.dumps(summary, indent=2))
    return dict(
        samples=records,
        summary=summary,
        sha256=hashes,
        cpus=cpu,
        threads=workers,
        repeats=repeats,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--exe", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    sub = p.add_subparsers(dest="operation", required=True)
    ctl = sub.add_parser("controls")
    ctl.add_argument(
        "--fixtures",
        type=Path,
        required=True,
        help="source_quality.py's generated source directory",
    )
    bench = sub.add_parser("time")
    bench.add_argument("--first", type=Path, required=True)
    bench.add_argument("--second", type=Path, required=True)
    bench.add_argument("--sizes", nargs="+", default=["2560x2880", "5120x2880"])
    bench.add_argument("--threads", type=int, default=4)
    bench.add_argument("--repeat", type=int, default=4)
    bench.add_argument("--cpu", default=None)
    bench.add_argument(
        "--variants",
        nargs="+",
        choices=["full", "disc", "stream", "rgb", "compact", "inplace"],
        default=["full", "disc", "stream"],
    )
    args = p.parse_args()
    out = args.output.resolve()
    out.mkdir()
    if args.operation == "controls":
        data = controls(args.exe, out, args.fixtures.resolve())
    else:
        extents = [tuple(map(int, value.split("x"))) for value in args.sizes]
        data = timed(
            args.exe,
            out,
            args.first,
            args.second,
            args.cpu,
            args.repeat,
            extents,
            args.threads,
            args.variants,
        )
    (out / "summary.json").write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
