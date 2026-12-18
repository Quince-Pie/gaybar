#!/usr/bin/env python3
"""Compare complete native plan discovery for byte-validated header alternatives."""
import argparse
import csv
from contextlib import ExitStack
import fcntl
from io import BytesIO
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import time

from PIL import Image
from visual import plan


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workers", type=Path, required=True,
                        help="directory with header-{0,whole,prefix,select} controls")
    parser.add_argument("--output", type=Path, required=True, help="new directory")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--rows", type=int, default=256)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--stage", choices=("select", "confirm"), required=True)
    parser.add_argument("--tiny", type=Path, required=True)
    parser.add_argument("--png", type=Path, required=True)
    parser.add_argument("--jpeg", type=Path, required=True)
    parser.add_argument("--tiff", type=Path, required=True)
    parser.add_argument("--extra", type=Path, nargs="*", default=[])
    args = parser.parse_args()
    if args.repeat < 1 or args.rows < 1:
        parser.error("positive --rows and --repeat required")
    root = args.output.resolve()
    root.mkdir(parents=True)
    samples = root / "inputs"
    samples.mkdir()
    # Link only files we own; preserve metadata and original hard-link counts.
    names = ("tiny", "png", "jpeg", "tiff")
    basic = {}
    for name in names:
        basic[name] = samples / name
        shutil.copyfile(getattr(args, name), basic[name])
    buf = BytesIO()
    Image.new("RGB", (128, 128), (128, 20, 50)).save(buf, format="JPEG")
    original = buf.getvalue()
    basic["late"] = samples / "late.jpg"
    basic["late"].write_bytes(original[:2] + b"\xff\xfe" + struct.pack(">H", 16386)
                              + b"x" * 16384 + original[2:])
    diverse = list(basic.values())
    for index, source in enumerate(args.extra):
        copy = samples / f"extra-{index}"
        shutil.copyfile(source, copy)
        diverse.append(copy)
    cases = {"mixed-unique": diverse}
    cases |= {f"{name}-aliases": [path] * args.rows for name, path in basic.items()}
    cases["mixed-aliases"] = [diverse[i % len(diverse)] for i in range(args.rows)]
    for name, inputs in (("tiny-dir", [basic["tiny"]]), ("diverse-dir", diverse)):
        directory = root / name
        directory.mkdir()
        for index in range(args.rows):
            os.link(inputs[index % len(inputs)], directory / f"{index:05}")
        cases[name] = [directory]

    programs = {label: (args.workers / f"header-{label}").resolve()
                for label in ("0", "whole", "prefix", "select")}
    with ExitStack() as stack, (root / "runs.csv").open("w") as output:
        plans = {}
        for name, files in cases.items():
            fd = os.memfd_create("header-plan", os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
            stack.callback(os.close, fd)
            encoded = plan("auto", files, False)
            assert os.write(fd, encoded) == len(encoded)
            fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK
                        | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SEAL)
            plans[name] = fd
        os.sched_setaffinity(0, {args.cpu})
        rng = random.Random(7171 if args.stage == "select" else 4343)
        cells = [(case, mode) for case in plans for mode in programs]
        writer = csv.writer(output)
        writer.writerow(["case", "method", "rep", "elapsed_ns"])
        for rep in range(args.repeat + 1):
            order = cells.copy()
            rng.shuffle(order)
            for case, mode in order:
                start = time.monotonic_ns()
                subprocess.run([programs[mode], "--check"], stdin=plans[case], cwd=root,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
                elapsed = time.monotonic_ns() - start
                if rep:
                    writer.writerow([case, mode, rep, elapsed])
            output.flush()


if __name__ == "__main__":
    main()
