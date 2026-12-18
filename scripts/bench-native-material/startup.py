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
    native,
    panel,
    presented,
    read_events,
    stop,
    usage,
    wait_for,
    wire,
)

parser = argparse.ArgumentParser()
parser.add_argument("out")
parser.add_argument("--blocks", type=int, default=48)
parser.add_argument("--trace", action="store_true")
args = parser.parse_args()
st = Stack(args.out)
trials = [
    ("old", "plain"),
    ("new", "plain"),
    ("old", "three"),
    ("face", "three"),
    ("new", "three"),
    ("old", "dense"),
    ("face", "dense"),
    ("new", "dense"),
]
rng = random.Random(1847)
try:
    pulse = backdrop(st)
    for s in ("plain", "three", "dense"):
        (st.out / (s + ".kdl")).write_text(panel(s))
    journal = st.scope.enter_context(
        (st.out / "startup.jsonl").open("x", buffering=1, encoding="utf-8")
    )
    for block in range(-3, args.blocks):
        order = trials.copy()
        rng.shuffle(order)
        for mode, shape in order:
            name = f"start-{block + 3}-{mode}-{shape}"
            ev, sock, env = envpanel(st, name, hide=mode == "face", trace=args.trace)
            bar = baseline if mode == "old" else native
            t = time.monotonic_ns()
            p = st.launch(
                name, [bar, "run", st.out / (shape + ".kdl")], core=BAR_CPU, opts=env
            )
            try:
                got = wait_for(
                    lambda: (
                        presented(ev)
                        or (("EXIT", p.returncode) if p.poll() is not None else None)
                    )
                )
                if got[0] == "EXIT":
                    raise RuntimeError(
                        (name, got, (st.out / (name + ".log")).read_text()[-1800:])
                    )
                first = got[0]
                start = next(
                    x for x in read_events(ev) if x[0] == 1 and x[1] == first[1]
                )
                assert t <= start[2] <= first[3] <= first[2], (t, start, first)
                peak = usage(p.pid, details=block >= 0 and block % 4 == 0)
            finally:
                stop(p)
            record = dict(
                block=block,
                mode=mode,
                shape=shape,
                submit_ms=(start[2] - t) / 1e6,
                present_ms=(first[3] - t) / 1e6,
                submit_to_present_ms=(first[3] - start[2]) / 1e6,
                **peak,
            )
            if args.trace:
                record |= wire(st.out / (name + ".log"))
            journal.write(json.dumps(record) + "\n")
            ev.unlink()
    print(
        "startup rows",
        len((st.out / "startup.jsonl").read_text().splitlines()),
        flush=True,
    )
finally:
    st.close()
