#!/usr/bin/env python3
"""Compare encoded identity and private decoder capture with matched native workloads."""

import argparse
import csv
import os
from pathlib import Path
import random
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--input", type=Path, nargs="+", required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory")
    parser.add_argument("--stage", choices=("select", "confirm"), required=True)
    parser.add_argument("--family", choices=("identity", "capture", "threads"), required=True)
    parser.add_argument("--cpu", type=str, nargs="+", required=True,
                        help="one CPU for identity/capture; sets such as 12 8-11 8-15 for threads")
    parser.add_argument("--repeat", type=int, help="override the published repetition count")
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True)
    if args.family != "threads" and len(args.cpu) != 1:
        parser.error("supply one CPU for single-thread controls")
    if args.repeat is not None and args.repeat < 1:
        parser.error("positive --repeat required")
    corpus = root / "inputs"
    corpus.mkdir()
    inputs = []
    for i, src in enumerate(args.input):
        destination = corpus / f"{i}-{src.name}"
        shutil.copyfile(src, destination)
        with destination.open("r+b") as copy:
            os.fsync(copy.fileno())
        inputs.append(destination)
    selected = args.stage == "select"
    seed = {"identity": (65017, 92314), "capture": (619, 191), "threads": (1452, 6723)}
    rng = random.Random(seed[args.family][0 if selected else 1])
    if args.family == "identity":
        methods = (["none", "equal", "sha256", "blake3", "sha256-snapshot", "blake3-snapshot",
                    "sha256-memfd", "blake3-memfd", "sha256-mapped", "blake3-mapped",
                    "sha256-twice-mapped", "blake3-twice-mapped"] if selected else
                   ["equal", "sha256", "blake3", "blake3-snapshot", "blake3-memfd",
                    "blake3-mapped", "blake3-twice-mapped"])
    elif args.family == "capture":
        methods = ["blake3-memfd", "blake3-disk", "blake3-memfd-consume", "blake3-disk-consume",
                   "blake3-twice-memfd", "blake3-twice-disk"]
    else:
        methods = ["blake3", "blake3-parallel", "blake3-parallel-mapped"]
    cases = []
    for src in inputs:
        for method in methods:
            for cold in ([0] if args.family == "threads" else [0, 1]):
                sizes = [262144]
                if args.family == "threads":
                    sizes.append(4194304)
                elif (args.family == "identity" and selected and not cold
                      and method in ("sha256", "blake3", "blake3-mapped", "blake3-memfd")):
                    sizes = [65536, 262144, 1048576]
                for chunk in sizes:
                    for affinity in args.cpu:
                        cases.append((src, method, cold, chunk, affinity))
    rng.shuffle(cases)
    with (root / "runs.csv").open("w") as output:
        writer = csv.writer(output)
        writer.writerow(("source", "affinity", "method", "bytes", "cold", "chunk", "resident_pages",
                         "repeat", "elapsed_ns", "thread_cpu_ns", "process_cpu_ns", "raw_digest"))
        for src, method, cold, chunk, affinity in cases:
            if args.family == "capture":
                repeats = 7 if selected else 9
            elif args.family == "threads":
                repeats = 6
            elif src.stat().st_size < 100000:
                repeats = 17
            else:
                repeats = (5 if cold else 7) if selected else 9
            proc = subprocess.run(["taskset", "-c", affinity, args.native.resolve(), method, src,
                                   root, str(chunk), str(cold), str(args.repeat or repeats)],
                                  text=True, capture_output=True)
            if proc.returncode:
                raise RuntimeError(f"{method} failed ({proc.returncode})\n{proc.stderr}")
            for row in csv.reader(proc.stdout.splitlines()):
                writer.writerow([src.name, affinity, *row])
            output.flush()


if __name__ == "__main__":
    main()
