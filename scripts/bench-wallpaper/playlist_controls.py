#!/usr/bin/env python3
"""Build complete wallpaper workers with different plan-local header indexes."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=Path.cwd())
    parser.add_argument("--shaders", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--variants", nargs="+", default=["0", "1", "16", "64", "full", "select"],
                        choices=("0", "1", "16", "64", "full", "select", "whole", "prefix"))
    args = parser.parse_args()
    repo = args.repo.resolve()
    out = args.output.resolve()
    out.mkdir()
    (out / "src").mkdir()
    (out / "vendor").mkdir()
    for directory in ("reactor", "protocol", "gpu", "wayland", "source", "media"):
        (out / "src" / directory).symlink_to(repo / "src" / directory)
    (out / "protocol").symlink_to(repo / "protocol")
    (out / "vendor/linux-6.18").symlink_to(repo / "vendor/linux-6.18")
    shutil.copytree(repo / "src/wallpaper", out / "src/wallpaper")
    shutil.copytree(repo / "src/material", out / "src/material")
    source = out / "src/wallpaper/session.c"
    original = source.read_text()
    plan = out / "src/wallpaper/plan_private.h"
    original_plan = plan.read_text()
    # Start from the selected implementation, reverse only its private header
    # index contract for the original bounded controls. Worker startup, KDL
    # decoder, directory order, libvips calls and cleanup stay identical.
    fixed = Path(__file__).with_name("header_direct.inc").read_text()
    begin = original.index("enum { INLINE_HEADERS = ")
    end = original.index("static bool header_bytes(", begin)
    begin_window = original.index("struct header_window {")
    begin_scan = original.index("static int scan_directory(", end)
    check = original.index("static bool check_image_header(", end)
    for label in args.variants:
        plan_text = original_plan
        if label == "select":
            variant = original
        elif label == "full":
            marker = "h->multiple || may_alias || st->st_nlink > 1"
            assert original.count(marker) == 1
            variant = original.replace(marker, "true; /* Index every successful header. */\n    (void)may_alias")
        elif label == "0":
            direct = """struct checked_headers { bool multiple; };

static bool check_image_header(struct checked_headers *h, int fd, const struct stat *st,
                               bool may_alias)
{
    (void)h;
    (void)st;
    (void)may_alias;
    return image_header_valid(fd);
}

"""
            variant = original[:begin_window] + direct + original[begin_scan:]
            plan_text = plan_text.replace("    free(headers.grown);\n", "")
        elif label == "prefix":
            start = original.index("enum { COMPLETE_HEADER = ", end)
            fallback = "remaining_header(h, fd, (uint64_t)st->st_size, bytes, retain)"
            probe = original[check:begin_scan]
            assert probe.count(fallback) == 3
            variant = original[:start] + probe.replace(fallback, "image_header_valid(fd)") + original[begin_scan:]
        elif label == "whole":
            complete = original.index("enum { COMPLETE_HEADER = ", end)
            whole = Path(__file__).with_name("header_whole.inc").read_text()
            variant = original[:begin_window] + original[begin:complete] + whole + original[begin_scan:]
        else:
            slots = int(label)
            body, matches = re.subn(r"HEADER_SLOTS = \d+", f"HEADER_SLOTS = {slots}", fixed)
            assert matches == 1
            variant = original[:begin] + body + original[end:]
            plan_text = plan_text.replace("    free(headers.grown);\n", "")
        plan.write_text(plan_text)
        source.write_text(variant)
        subprocess.run(["make", "-s", "-j8", "-f", "src/wallpaper/Makefile",
                        f"PRECOMPILED_SHADER_DIR={args.shaders.resolve()}"], cwd=out, check=True)
        shutil.copy2(out / "build/wallpaper/gaybar-wallpaper", out / f"header-{label}")


if __name__ == "__main__":
    main()
