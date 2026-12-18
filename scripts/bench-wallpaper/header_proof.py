#!/usr/bin/env python3
"""Validate every descriptor-generation field, index growth, and allocation failure."""

import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    src = (args.repo / "src/wallpaper/session.c").read_text()
    i = src.index("enum { INLINE_HEADERS = ")
    j = src.index("static bool header_bytes(", i)
    (args.output / "header_under_test.h").write_text(src[i:j])
    binary = args.output / "proof"
    subprocess.run(
        [
            args.cc,
            "-std=c23",
            "-O1",
            "-g",
            "-fsanitize=address,undefined",
            "-I",
            str(args.output),
            "-I",
            str(args.repo.resolve() / "src"),
            Path(__file__).with_suffix(".c"),
            "-o",
            binary,
        ],
        check=True,
    )
    subprocess.run([binary.resolve()], check=True)


if __name__ == "__main__":
    main()
