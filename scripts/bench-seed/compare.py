#!/usr/bin/env python3
"""Compare complete sparse disk staging and durable publication on real filesystems."""

import argparse
import csv
import hashlib
import os
from pathlib import Path
import random
import statistics
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[1] / "src"
BLOCK = 4096
MIB = 1024**2


def variant(name, root):
    source = (SRC / "system/publication.c").read_text()
    chunk = {
        "single-write": 64,
        "64k": 64,
        "256k": 256,
        "1m": 1024,
        "clone-stream": 256,
    }[name]
    marker = "COPY_BYTES = 256 * 1024"
    assert source.count(marker) == 1
    source = source.replace(marker, f"COPY_BYTES = {chunk} * 1024")
    if name == "single-write":
        # Retain extent traversal, optimized block comparison, source verification and publication.
        first = source.index("            size_t run = 0;")
        end = source.index("            pos += (off_t)n;", first)
        source = (
            source[:first]
            + """
            for (size_t i = 0; i < n;) {
                size_t block = n - i < PAGE_BYTES ? n - i : PAGE_BYTES;
                bool zero = !memcmp(buffer + i, zero_page, block);
                if (cloned && zero)
                    r = punch(destination, pos + (off_t)i, pos + (off_t)(i + block));
                else if (!cloned && !zero)
                    r = transfer(destination, buffer + i, pos + (off_t)i, block, false);
                if (r) goto done;
                i += block;
            }
"""
            + source[end:]
        )
    if name == "clone-stream":
        start = source.index("        int r = sparsify(file->fd, file->fd, size")
        end = source.index("        struct gb_pending_file captured", start)
        source = source[:start] + "        int r;\n" + source[end:]
    path = root / (name + ".c")
    path.write_text(source)
    binary = root / name
    subprocess.run(
        [
            os.environ.get("CC", "cc"),
            "-std=c23",
            "-D_GNU_SOURCE",
            "-O3",
            "-I" + str(SRC),
            "-I" + str(SRC / "system"),
            str(path),
            str(HERE / "stage.c"),
            "-o",
            str(binary),
        ],
        check=True,
    )
    return binary


def fixture(path, size, layout):
    block = bytes(range(256)) * 16
    with path.open("wb") as f:
        f.truncate(size)
        if layout == "holes":
            return
        if layout == "dense":
            for _ in range(size // MIB):
                f.write(block * 256)
        else:
            stride = {"sparse": MIB, "alternating": 2 * BLOCK}[layout]
            for at in range(0, size, stride):
                f.seek(at)
                f.write(block)


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--volume", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--stage", choices=["select", "confirm"], required=True)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument(
        "--variants", nargs="+", default=["single-write", "64k", "256k", "1m"]
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    binaries = {n: variant(n, args.output) for n in args.variants}
    os.sched_setaffinity(0, {args.cpu})
    rng = random.Random({"select": 751, "confirm": 1029}[args.stage])
    with tempfile.TemporaryDirectory(dir=args.volume) as work:
        work = Path(work)
        layouts = {"bundle": args.bundle}
        for name in ("holes", "sparse", "alternating", "dense"):
            layouts[name] = work / name
            fixture(layouts[name], 16 * MIB, name)
        checksums = {name: sha(path) for name, path in layouts.items()}
        cases = [(name, policy) for name in layouts for policy in binaries]
        records = []
        for rep in range(-1, args.repeat):
            rng.shuffle(cases)
            for name, policy in cases:
                data = subprocess.check_output(
                    [binaries[policy], layouts[name], work], text=True
                )
                wall, cpu, rss, blocks = map(int, data.split())
                published = work / "prepared"
                if sha(published) != checksums[name]:
                    raise RuntimeError(f"{policy} published incorrect bytes for {name}")
                published.unlink()
                if rep >= 0:
                    records.append((rep, name, policy, wall, cpu, rss, blocks))
        with (args.output / "trials.csv").open("w") as f:
            writer = csv.writer(f)
            writer.writerow(
                ["rep", "layout", "policy", "wall_ns", "cpu_ns", "rss_kib", "blocks"]
            )
            writer.writerows(records)
        for name, policy in sorted(cases):
            rows = [r for r in records if r[1:3] == (name, policy)]
            walls = [r[3] / 1e6 for r in rows]
            print(
                f"{name:12} {policy:14} wall median/max {statistics.median(walls):7.3f}"
                f"/{max(walls):7.3f} ms   CPU {statistics.median(r[4] for r in rows) / 1e6:7.3f}"
                f" ms   blocks {sorted({r[6] for r in rows})}"
            )


if __name__ == "__main__":
    main()
