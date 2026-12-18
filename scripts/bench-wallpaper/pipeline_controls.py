#!/usr/bin/env python3
"""Build public-path optical compiler controls from qualified Gaybar Nix packages."""

import argparse
from pathlib import Path
import json
import shlex
import subprocess
import sys

HERE = Path(__file__).resolve().parent


def change(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f"phase changed; review source before applying {old!r}")
    return s.replace(old, new)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--package",
        type=Path,
        required=True,
        help="release with selective optical preparation",
    )
    p.add_argument(
        "--baseline-package",
        type=Path,
        required=True,
        help="matched release with all programs upfront",
    )
    p.add_argument("--work", type=Path, required=True, help="new work directory")
    p.add_argument(
        "--controls",
        nargs="+",
        choices=("eager", "demand", "post", "during", "one", "two", "four", "eight"),
        default=["eager", "demand", "post", "during", "one", "two", "four", "eight"],
    )
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--prepare-only", action="store_true")
    a = p.parse_args()
    out = a.work.resolve()
    out.mkdir()
    for name in a.controls:
        run = out / name
        pkg = a.baseline_package if name == "eager" else a.package
        subprocess.run(
            [
                sys.executable,
                HERE / "presentation_probe.py",
                "--package",
                pkg.resolve(),
                "--work",
                run,
                "--jobs",
                str(a.jobs),
                "--prepare-only",
            ],
            check=True,
        )
        if name != "eager":
            session = run / "source/src/wallpaper/session.c"
            renderer = run / "source/src/wallpaper/renderer.c"
            source = session.read_text()
            lanes = {"one": 1, "two": 2, "four": 4, "eight": 8}.get(name, 1)
            source = change(
                source,
                "job->lanes = min_u32(s->decode_lanes, 4u);",
                f"job->lanes = min_u32(s->decode_lanes, {lanes}u);",
            )
            if name in {"demand", "post", "during"}:
                # Force the same optical programs regardless of the two configured recipes.
                s = renderer.read_text()
                s = change(
                    s,
                    "o->material_groups = groups;",
                    "(void)groups;\n    o->material_groups = GB_WALL_VK_ALL_MATERIALS;",
                )
                renderer.write_text(s)
            if name in {"demand", "post"}:
                source = change(
                    source,
                    "    prewarm_output(o);\n    if (wl_list_empty(&o->decode_link))",
                    "    if (wl_list_empty(&o->decode_link))",
                )
            if name == "post":
                p0 = """        if (!state->handoff)
            present_commit(output, first_boot ? "boot" : output->transition_immediate ? "plain" : "end", progress);"""
                repl = """        if (!state->handoff) {
            present_commit(output, first_boot ? "boot" : output->transition_immediate ? "plain" : "end", progress);
            if (first_boot && output->num_items > 1) prewarm_output(output);
        }"""
                source = change(source, p0, repl)
                plan = run / "source/src/wallpaper/plan_private.h"
                plan.write_text(
                    change(
                        plan.read_text(),
                        '            present_commit(o, "handoff", 1);',
                        '            present_commit(o, "handoff", 1);\n            if (o->num_items > 1) prewarm_output(o);',
                    )
                )
            session.write_text(source)
        if not a.prepare_only:
            subprocess.run([run / "build.sh"], check=True)
    provenance = json.loads((out / a.controls[0] / "provenance.json").read_text())
    compile_phase = [
        "cc",
        "-O2",
        "-fPIC",
        "-shared",
        str(HERE / "pipeline_phase.c"),
        "-ldl",
        "-o",
        str(out / "pipeline_phase.so"),
    ]
    command = ["nix-shell", provenance["drv"], "--run", shlex.join(compile_phase)]
    (out / "build-phase.sh").write_text("#!/bin/sh\nexec " + shlex.join(command) + "\n")
    if not a.prepare_only:
        subprocess.run(command, check=True)


if __name__ == "__main__":
    main()
