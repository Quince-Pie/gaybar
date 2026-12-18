"""Report successful benchmark phases, including paired block uncertainty."""

import argparse
import json
import math
import random
from collections import defaultdict
from pathlib import Path
from statistics import median

try:
    import numpy as np
except ModuleNotFoundError:
    np = None


def percentile(values, fraction):
    ordered = sorted(values)
    position = (len(ordered) - 1) * fraction
    left = math.floor(position)
    right = math.ceil(position)
    return ordered[left] + (ordered[right] - ordered[left]) * (position - left)


def quantiles(values):
    return (
        " / ".join(f"{percentile(values, q):.3f}" for q in (0.5, 0.95, 0.99))
        if values
        else "unavailable"
    )


def read(container, name, key):
    if not (container / name).exists():
        return {}
    groups = defaultdict(list)
    for line in (container / name).read_text(encoding="utf-8").splitlines():
        row = json.loads(line)
        if row["block"] >= 0:
            groups[(row[key], row["mode"])].append(row)
    return groups


def paired(left, right, metric):
    l = {r["block"]: metric(r) for r in left}
    r = {r["block"]: metric(r) for r in right}
    differences = [
        l[k] - r[k]
        for k in sorted(l.keys() & r.keys())
        if l[k] is not None and r[k] is not None
    ]
    if not differences:
        return "unavailable"
    if np is not None:
        rng = np.random.default_rng(189)
        sampled = rng.choice(differences, (10000, len(differences)), replace=True)
        low, high = np.percentile(np.median(sampled, axis=1), [2.5, 97.5])
    else:
        rng = random.Random(189)
        sample = [
            median(rng.choices(differences, k=len(differences))) for _ in range(10000)
        ]
        low, high = percentile(sample, 0.025), percentile(sample, 0.975)
    return f"{median(differences):+.3f} [{low:+.3f}, {high:+.3f}]"


def gpu(row, owner):
    val = row[owner + "_gpu_ms"].get("gfx")
    return val / row["frames"] if val is not None else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    engine = f"NumPy {np.__version__}" if np is not None else "Python standard library"
    print(f"Bootstrap generator: {engine} (seed 189)")
    startup = read(args.run, "start-sample/startup.jsonl", "shape")
    if startup:
        print("Startup times in ms as p50 / p95 / p99, with live RSS/PSS in KiB")
        for (shape, mode), rows in sorted(startup.items()):
            pss = [r["pss_kib"] for r in rows if r["pss_kib"]]
            rss = [r["rss_kib"] for r in rows if r["pss_kib"]]
            fd = [r["fd"] for r in rows if r["pss_kib"]]
            print(
                shape,
                mode,
                "n",
                len(rows),
                "precommit",
                quantiles([r["submit_ms"] for r in rows]),
                "first presentation",
                quantiles([r["present_ms"] for r in rows]),
                "scheduled CPU",
                quantiles([r["cpu"] / 1e6 for r in rows]),
                "live PSS/RSS/fds",
                tuple(median(q) if q else None for q in (pss, rss, fd)),
            )
        for (shape, mode), rows in sorted(startup.items()):
            if mode != "new":
                continue
            for control in ("old", "face"):
                if other := startup.get((shape, control)):
                    print(
                        "Paired",
                        shape,
                        mode,
                        control,
                        "first-present and scheduled CPU median [95% bootstrap CI], ms",
                        paired(rows, other, lambda r: r["present_ms"]),
                        paired(rows, other, lambda r: r["cpu"] / 1e6),
                    )
    wall = read(args.run, "wall-sample/background.jsonl", "shape")
    if wall:
        print(
            "Changing wallpaper frame latency and compositor CPU/GPU batch means in ms as p50 / p95 / p99"
        )
        for (shape, mode), rows in sorted(wall.items()):
            print(
                shape,
                mode,
                "frames",
                sum(r["frames"] for r in rows),
                "present",
                quantiles([v for r in rows for v in r["present_ms"][1:]]),
                "bar total scheduled CPU",
                sum(r["bar_cpu_ms"] for r in rows),
                "bar extra frames",
                sum(r["bar_extra_feedback"] for r in rows),
                "Niri CPU/frame",
                quantiles([r["niri_cpu_ms"] / r["frames"] for r in rows]),
                "Niri GPU/frame",
                quantiles([v for r in rows if (v := gpu(r, "niri")) is not None]),
                "Weston GPU/frame",
                quantiles([v for r in rows if (v := gpu(r, "weston")) is not None]),
            )
            if mode == "new" and (face := wall.get((shape, "face"))):
                print(
                    "Paired",
                    shape,
                    "blur over face-only Niri graphics/CPU per frame, median [95% bootstrap CI], ms",
                    paired(rows, face, lambda r: gpu(r, "niri")),
                    paired(rows, face, lambda r: r["niri_cpu_ms"] / r["frames"]),
                )
    dynamic = read(args.run, "dyn-sample/dynamic.jsonl", "kind")
    if dynamic:
        print(
            "Provider data updates and per-update scheduled bar CPU in ms as p50 / p95 / p99"
        )
        for key, rows in sorted(dynamic.items()):
            print(
                *key,
                "frames",
                sum(r["frames"] for r in rows),
                "precommit",
                quantiles([v[0] for r in rows for v in r["samples"]]),
                "present",
                quantiles([v[1] for r in rows for v in r["samples"]]),
                "CPU/update",
                quantiles([r["bar_cpu_ms"] / r["frames"] for r in rows]),
            )
    for filename, field in (
        ("startup-trace/startup.jsonl", "shape"),
        ("dynamic-trace/dynamic.jsonl", "kind"),
    ):
        for key, rows in sorted(read(args.run, filename, field).items()):
            count = rows[-1].get("counts")
            if count is None:
                count = {
                    name: rows[-1][name]
                    for name in (
                        "effects",
                        "regions",
                        "adds",
                        "commits",
                        "attach",
                        "feedback",
                        "requests",
                    )
                }
            print("Protocol counts", *key, count)


if __name__ == "__main__":
    main()
