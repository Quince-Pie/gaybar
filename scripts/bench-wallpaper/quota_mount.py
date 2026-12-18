#!/usr/bin/env python3
"""Compare namespace-safe file cache publication and both Linux mount notification authorities."""

import argparse, os, subprocess, tempfile, sys
from pathlib import Path

here = Path(__file__).resolve().parent
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("phase", choices=["proof", "timing"])
p.add_argument("output", type=Path)
p.add_argument("--repo", type=Path, default=here.parents[1])
p.add_argument("--cpu", type=int, required=True)
p.add_argument("--cc", default="cc")
a = p.parse_args()
a.output = a.output.resolve()
src = a.repo.resolve() / "src"
wall = src / "wallpaper"
os.sched_setaffinity(0, {a.cpu})
body = (wall / "cache.c").read_text()
for name in ("selected", "list", "scan"):
    target = a.output / "controls" / name
    target.mkdir(parents=True, exist_ok=True)
    c = body
    if name == "list":
        old = "c->watch->mount_fd = mount_events(st.stx_mnt_id);"
        assert c.count(old) == 1
        c = c.replace(old, "c->watch->mount_fd = -1;")
    elif name == "scan":
        old = "if (c->scan_visits != WATCH_AFTER_VISITS)"
        assert c.count(old) == 1
        c = c.replace(old, "if (true)")
    (target / "cache.c").write_text(c)
    for fixture, exe in (
        (here / "quota_mount.c", "proof"),
        (here / "quota_work.c", "work"),
    ):
        subprocess.run(
            [
                a.cc,
                "-D_GNU_SOURCE",
                "-std=c23",
                "-pthread",
                "-O3",
                "-UNDEBUG",
                "-I" + str(src),
                "-I" + str(wall),
                fixture,
                target / "cache.c",
                "-o",
                target / exe,
            ],
            check=True,
        )
    if a.phase == "proof":
        for parent in (a.output, Path("/dev/shm")):
            for case in ("blocked", "fit", "read", "shared", "move"):
                with tempfile.TemporaryDirectory(dir=parent) as tmp:
                    subprocess.run(
                        [
                            "unshare",
                            "--user",
                            "--map-root-user",
                            "--mount",
                            "--",
                            target / "proof",
                            tmp,
                            case,
                            *(["no-watch"] if name == "scan" else []),
                        ],
                        check=True,
                    )
if a.phase == "timing":
    with tempfile.TemporaryDirectory(dir=a.output) as tmp:
        subprocess.run(
            [
                "unshare",
                "--user",
                "--map-root-user",
                "--mount",
                "--",
                sys.executable,
                here / "quota_mount_trials.py",
                a.output,
                tmp,
                str(a.cpu),
            ],
            check=True,
        )
