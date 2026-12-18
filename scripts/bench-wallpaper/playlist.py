#!/usr/bin/env python3
"""Measure complete sealed-plan discovery with named files and directory expansion."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import time

from visual import plan


def probe(worker, plan_fd, directory, trace=None):
    command = [worker, "--check"]
    if trace is not None:
        command = ["strace", "-qq", "-c", "-e", "trace=%%stat", "-o", trace, *command]
    start = time.monotonic_ns()
    subprocess.run(command, cwd=directory, stdin=plan_fd, check=True)
    return (time.monotonic_ns() - start) / 1e6


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--baseline-worker", type=Path, required=True)
    p.add_argument("--worker", type=Path, required=True)
    p.add_argument("--contender", type=Path, action="append", default=[])
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--count", type=int, default=1024)
    p.add_argument("--repeat", type=int, default=25)
    p.add_argument("--cpu", type=int, required=True)
    p.add_argument("--candidate-first", action="store_true")
    p.add_argument("--images", nargs="+", type=Path, help="named input files in playlist order")
    p.add_argument("--cohort", type=int, action="append", default=[],
                   help="additional distinct inodes interleaved across a whole directory")
    p.add_argument("--cases", nargs="+", help="run only these named cases")
    p.add_argument("--no-strace", action="store_true")
    args = p.parse_args()
    if args.count < 1 or args.repeat < 2:
        p.error("positive entry count and at least two repetitions required")
    os.sched_setaffinity(0, {args.cpu})
    out = args.output.resolve()
    out.mkdir(parents=True)
    linked = out / "hardlinks"
    unique = out / "distinct"
    mixed = out / "interleaved"
    linked.mkdir()
    unique.mkdir()
    mixed.mkdir()
    fixture = Path(__file__).resolve().parent / "fixtures/a.png"
    shutil.copyfile(fixture, linked / "first.png")
    for i in range(1, args.count):
        os.link(linked / "first.png", linked / f"{i}.png")
    for i in range(args.count):
        shutil.copyfile(fixture, unique / f"{i}.png")
        os.link(unique / f"{i % min(16, args.count)}.png", mixed / f"{i:05}.png")
    cases = []
    for cohort in args.cohort:
        if not 1 <= cohort <= args.count:
            p.error("cohort size must be between one and --count")
        aliases = out / f"aliases-{cohort}"
        singles = out / f"singles-{cohort}"
        symbolic = out / f"symlinks-{cohort}"
        aliases.mkdir()
        singles.mkdir()
        symbolic.mkdir()
        for i in range(cohort):
            # Separate inodes prevent the hardlinks in the other controls from
            # changing the link count of explicit names and symlink targets.
            shutil.copyfile(fixture, singles / f"{i}.png")
        for i in range(args.count):
            os.link(unique / f"{i % cohort}.png", aliases / f"{i:06}.png")
            os.symlink(singles / f"{i % cohort}.png", symbolic / f"{i:06}.png")
        cases.extend([(f"aliases-{cohort}", [aliases]),
                      (f"symlinks-{cohort}", [symbolic]),
                      (f"named-cycle-{cohort}", [singles / f"{i % cohort}.png" for i in range(args.count)]),
                      (f"repeat-directory-{cohort}", [singles] * (args.count // cohort))])
    # Keep the distinct-only fixture independent of hard links in other cases.
    pristine = out / "distinct-single-link"
    pristine.mkdir()
    for i in range(args.count):
        shutil.copyfile(fixture, pristine / f"{i}.png")
    cases.append(("distinct-single-link", [pristine]))
    workers = [path.resolve() for path in [args.baseline_worker, args.worker, *args.contender]]
    digests = {}
    for worker in workers:
        with worker.open("rb") as binary:
            digests[str(worker)] = hashlib.file_digest(binary, "sha256").hexdigest()
    result = {
        "cpu": args.cpu, "count": args.count, "repeat": args.repeat,
        "workers": digests,
        "measurements": [],
    }
    named = [path.resolve(strict=True) for path in args.images] if args.images else [fixture] * 6
    result["named"] = [str(path) for path in named]
    for label, sources in [("named", named), ("hardlinks", [linked]),
                           ("interleaved", [mixed]), ("distinct", [unique]), *cases]:
        if args.cases and label not in args.cases:
            continue
        fd = os.memfd_create("playlist-benchmark", os.MFD_ALLOW_SEALING)
        try:
            os.write(fd, plan("auto", sources, False))
            fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_GROW)
            samples = [[] for _ in workers]
            for i in range(args.repeat + 1):
                rotation = (i + args.candidate_first) % len(workers)
                order = [*range(rotation, len(workers)), *range(rotation)]
                for j in order:
                    elapsed = probe(workers[j], fd, out)
                    if i:
                        samples[j].append(elapsed)
            for j, values in enumerate(samples):
                trace = out / f"stat-{label}-{j}.txt"
                if not args.no_strace and shutil.which("strace"):
                    probe(workers[j], fd, out, trace)
                result["measurements"].append({
                    "case": label, "worker": str(workers[j]), "ms": values,
                    "p50_ms": statistics.median(values),
                    "p95_ms": statistics.quantiles(values, n=20, method="inclusive")[-1],
                })
        finally:
            os.close(fd)
    (out / "summary.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
