import argparse
import json
import random
import time

from common import (
    BAR_CPU,
    Stack,
    backdrop,
    baseline,
    envpanel,
    gpu,
    native,
    panel,
    presented,
    stop,
    usage,
    wait_for,
    wire,
)

parser = argparse.ArgumentParser()
parser.add_argument("out")
parser.add_argument("--blocks", type=int, default=8)
parser.add_argument("--frames", type=int, default=36)
parser.add_argument("--trace", action="store_true")
args = parser.parse_args()
rng = random.Random(31539)
st = Stack(args.out)
try:
    pulse = backdrop(st)
    for s in ("three", "dense"):
        (st.out / (s + ".kdl")).write_text(panel(s))
    journal = st.scope.enter_context(
        (st.out / "background.jsonl").open("x", buffering=1, encoding="utf-8")
    )
    for block in range(-1, args.blocks):
        trials = [
            ("old", "three"),
            ("face", "three"),
            ("new", "three"),
            ("face", "dense"),
            ("new", "dense"),
        ]
        rng.shuffle(trials)
        for mode, shape in trials:
            name = f"wall-{block + 1}-{mode}-{shape}"
            ev, sock, env = envpanel(st, name, mode == "face", args.trace)
            p = st.launch(
                name,
                [
                    baseline if mode == "old" else native,
                    "run",
                    st.out / (shape + ".kdl"),
                ],
                core=BAR_CPU,
                opts=env,
            )
            try:
                wait_for(lambda: presented(ev))
                for _ in range(6):
                    pulse()
                time.sleep(0.015)
                b = usage(p.pid)
                c = usage(st.n.pid)
                g, drm = gpu(st.n.pid)
                w = usage(st.w.pid)
                wg, wd = gpu(st.w.pid)
                count = len(presented(ev))
                wire0 = wire(st.out / (name + ".log")) if args.trace else {}
                start = time.monotonic_ns()
                samples = [pulse() for _ in range(args.frames)]
                elapsed = time.monotonic_ns() - start
                a = usage(p.pid)
                nc = usage(st.n.pid)
                ng, _ = gpu(st.n.pid)
                nw = usage(st.w.pid)
                nwg, _ = gpu(st.w.pid)
                for i in ("attach", "commits", "regions", "adds"):
                    if args.trace:
                        assert wire(st.out / (name + ".log"))[i] == wire0[i]
                assert len(presented(ev)) == count and count == 1
                row = dict(
                    block=block,
                    mode=mode,
                    shape=shape,
                    frames=len(samples),
                    present_ms=samples,
                    elapsed_ms=elapsed / 1e6,
                    bar_cpu_ms=(a["cpu"] - b["cpu"]) / 1e6,
                    niri_cpu_ms=(nc["cpu"] - c["cpu"]) / 1e6,
                    weston_cpu_ms=(nw["cpu"] - w["cpu"]) / 1e6,
                    niri_gpu_ms={k: (ng[k] - v) / 1e6 for k, v in g.items()},
                    weston_gpu_ms={k: (nwg[k] - v) / 1e6 for k, v in wg.items()},
                    drm=drm,
                    weston_drm=wd,
                    bar_extra_feedback=len(presented(ev)) - count,
                )
            finally:
                stop(p)
            journal.write(json.dumps(row) + "\n")
    print(
        "background batches",
        len((st.out / "background.jsonl").read_text().splitlines()),
    )
finally:
    st.close()
