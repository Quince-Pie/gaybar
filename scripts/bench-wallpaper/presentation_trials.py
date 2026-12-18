#!/usr/bin/env python3
"""Switch the running instrumented presenter and await each output's hardware presentation."""

import argparse
from pathlib import Path
import subprocess
import time


def wait_for_end(stream, outputs, deadline):
    submitted = {}
    shown = set()
    while time.monotonic() < deadline:
        offset = stream.tell()
        line = stream.readline()
        if not line.endswith(b"\n"):
            stream.seek(offset)
            time.sleep(0.02)
            continue
        row = line.rstrip(b"\n").split(b"\t")
        if row[0] == b"submit" and len(row) == 14 and row[9] == b"end":
            submitted[tuple(row[1:3])] = row[6].decode()
        if row[0] == b"presented" and len(row) == 8:
            output = submitted.pop(tuple(row[1:3]), None)
            if output in outputs:
                shown.add(output)
                if shown == outputs:
                    return
    raise TimeoutError(f"waiting for displayed endpoints on {sorted(outputs - shown)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--feedback", type=Path, required=True)
    parser.add_argument("--outputs", nargs="+", required=True)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    if args.trials < 1 or args.timeout <= 0:
        parser.error("trials and timeout must be positive")
    outputs = set(args.outputs)
    with args.feedback.open("rb") as stream:
        for run in range(args.trials):
            stream.seek(0, 2)
            deadline = time.monotonic() + args.timeout
            subprocess.run([args.binary, "wallpaper", "next"], check=True, timeout=args.timeout)
            wait_for_end(stream, outputs, deadline)
            print(f"Trial {run + 1} presented on {', '.join(sorted(outputs))}", flush=True)


if __name__ == "__main__":
    main()
