import json
import os
from argparse import ArgumentParser
from pathlib import Path
from random import Random
from statistics import median, quantiles
from subprocess import run

p = ArgumentParser()
p.add_argument("out", type=Path)
p.add_argument("series")
p.add_argument("seed", type=int)
p.add_argument("--blocks", type=int, default=4)
p.add_argument("--cpu", type=int, default=6)
p.add_argument("--reps", type=int, default=25)
p.add_argument("--variants", nargs="+", default=["fifo", "rb", "production"])
a = p.parse_args()
out = a.out.resolve()
os.sched_setaffinity(0, {a.cpu})
rng = Random(a.seed)
# Heterogeneous provider policies, common policies, all already due, and open slots.
cases = {
    "single": (1, 0, 0),
    "four-monotone-open": (4, 0, 0),
    "sixteen-monotone-open": (16, 0, 0),
    "sixtyfour-monotone-open": (64, 0, 0),
    "256-monotone-open": (256, 0, 0),
    "four-random-gated": (4, 2, 1),
    "sixteen-random-gated": (16, 2, 1),
    "64-few-shorter-gated": (64, 1, 1),
    "256-monotone-gated": (256, 0, 1),
    "256-few-shorter-gated": (256, 1, 1),
    "256-random-gated": (256, 2, 1),
    "1024-random-gated": (1024, 2, 1),
    "1024-reverse-gated": (1024, 3, 1),
    "256-same-deadlines-gated": (256, 4, 1),
    "256-random-mixed": (256, 2, 2),
    "256-random-open": (256, 2, 0),
}
groups = {}
checks = {}
with (out / (a.series + ".jsonl")).open("x", buffering=1) as emit:
    for block in range(a.blocks):
        order = [(c, k) for c in cases for k in a.variants]
        rng.shuffle(order)
        for c, k in order:
            n, s, g = cases[c]
            waves = max(1, 1536 // n)
            seed = a.seed + block * 7759 + list(cases).index(c) * 289
            proc = run(
                [out / (k + "-bench"), *map(str, [n, s, g, waves, a.reps, seed])],
                check=True,
                capture_output=True,
                text=True,
            )
            samples = [
                list(map(int, line.split(","))) for line in proc.stdout.splitlines()
            ]
            assert len(samples) == a.reps
            key = (block, c)
            assert checks.setdefault(key, [z[1] for z in samples]) == [
                z[1] for z in samples
            ]
            emit.write(
                json.dumps(
                    {
                        "block": block,
                        "case": c,
                        "variant": k,
                        "waves": waves,
                        "n": n,
                        "seed": seed,
                        "samples": samples,
                    }
                )
                + "\n"
            )
            groups.setdefault((c, k), []).extend(z[0] / waves for z in samples)
        print("block", block + 1, flush=True)
for c in cases:
    print(c, end=" ")
    for k in a.variants:
        xs = groups[c, k]
        print(
            k,
            round(median(xs), 1),
            round(quantiles(xs, n=100, method="inclusive")[98], 1),
            end=" ",
        )
    print()
