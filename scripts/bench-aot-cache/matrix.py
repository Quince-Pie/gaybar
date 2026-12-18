from pathlib import Path
from argparse import ArgumentParser
from random import Random
from subprocess import run
from tempfile import TemporaryDirectory
from statistics import median, quantiles
import json, os

p = ArgumentParser()
p.add_argument("output", type=Path)
p.add_argument("seed", type=int)
p.add_argument("--variants", nargs="+", required=True)
p.add_argument("--blocks", type=int, default=3)
p.add_argument("--reps", type=int, default=7)
p.add_argument("--roots", nargs="+", type=Path, required=True)
p.add_argument("--cpus", default="6,8,10,12")
p.add_argument("--small", action="store_true")
p.add_argument("--bin-dir", type=Path, default=Path(__file__).parent)
a = p.parse_args()
cores = [int(c) for c in a.cpus.split(",")]
os.sched_setaffinity(0, {cores[0]})
rng = Random(a.seed)
cases = {
    "cold-4k": ("cold", 4096, 0),
    "replace-4k": ("replace", 4096, 0),
    "warm-4k": ("warm", 4096, 0),
    "cold-256k": ("cold", 262144, 0),
    "replace-256k": ("replace", 262144, 0),
    "warm-256k": ("warm", 262144, 0),
    "under-32": ("scan", 32, 0),
    "under-512": ("scan", 512, 0),
    "one-512": ("scan", 512, 1),
    "half-256": ("scan", 256, 128),
    "all-256": ("scan", 256, 256),
    "four-cold-4k": ("parallel-cold", 4096, 0),
    "four-replace": ("parallel-replace", 4096, 0),
    "four-same": ("parallel-same", 4096, 0),
    "scan-and-three-new": ("parallel-scan", 512, 0),
}
cases.update(
    {
        "cold-then-evict-31": ("pipeline", 4096, 0),
        "four-cold-then-evict-31": ("parallel-pipeline", 4096, 0),
    }
)
if a.small:
    cases = {
        k: cases[k]
        for k in (
            "cold-4k",
            "replace-4k",
            "warm-4k",
            "under-512",
            "one-512",
            "half-256",
            "four-cold-4k",
            "four-same",
            "scan-and-three-new",
            "four-cold-then-evict-31",
        )
    }
a.output.mkdir(parents=True, exist_ok=False)
groups = {}
oracle = {}
with (a.output / "samples.jsonl").open("x", buffering=1) as emit:
    for block in range(a.blocks):
        order = [
            (str(root.resolve()), case, v)
            for root in a.roots
            for case in cases
            for v in a.variants
        ]
        rng.shuffle(order)
        for root, case, v in order:
            mode, n, k = cases[case]
            folder = Path(root)
            folder.mkdir(mode=0o700, parents=True, exist_ok=True)
            with TemporaryDirectory(dir=folder) as private:
                proc = run(
                    [
                        a.bin_dir / (v + "-bench"),
                        private,
                        mode,
                        str(n),
                        str(k),
                        str(a.reps),
                        a.cpus,
                    ],
                    capture_output=True,
                    text=True,
                )
                if proc.returncode:
                    raise RuntimeError((case, v, root, proc.stdout, proc.stderr))
                if list(Path(private).iterdir()):
                    raise RuntimeError("leftover cache entries")
            samples = [list(map(int, z.split(","))) for z in proc.stdout.splitlines()]
            assert len(samples) == a.reps
            check = [z[2] for z in samples]
            assert oracle.setdefault((block, case), check) == check
            emit.write(
                json.dumps(
                    dict(block=block, root=root, case=case, variant=v, samples=samples)
                )
                + "\n"
            )
            groups.setdefault((root, case, v), []).extend(samples)
        print("block", block + 1, flush=True)
for root in a.roots:
    for case in cases:
        print(root, case, end=" ")
        for v in a.variants:
            ss = groups[str(root.resolve()), case, v]
            total = [s[0] / 1000 for s in ss]
            publish = [s[1] / 1000 for s in ss]
            print(
                v,
                round(median(total), 2),
                round(quantiles(total, n=100, method="inclusive")[98], 2),
                round(median(publish), 2),
                end=" ",
            )
        print()
