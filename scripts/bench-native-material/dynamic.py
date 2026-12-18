import argparse
import json
import os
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
    presented,
    read_events,
    stop,
    usage,
    wait_for,
    wire,
)


def scene():
    return """schema 1
runtime renderer=skia-software-sdr
theme background="#00000000"
provider cpu module="bundle:modules/cpu.wasm" scope=global {
 (array)imports bar.monotonic_ns
 config interval="30ms"
 grants {
  stats kind=snapshot { config path=stat max_bytes=8192 }
  schedule kind=timer { config minimum_period="1ms" }
 }
}
view cell type=text {
 source provider=cpu table=cpu row=current
 parts { - column=user }
 style width=32 height=24 glass=rounded border_radius=6 text_align=center foreground="#ffffff"
}
view main layout=row {
 text "" { style width=12 height=12 background="#abcdef" }
 repeat {
  source provider=cpu table=cpu
  use cell
 }
}
output view=main height=48 exclusive_zone=0 layer=top edge=top input_region=none color_policy=compositor-default {
 glass style=regular appearance=dark elements=view radius=auto backdrop=auto
}
"""


class Stats:
    def __init__(self, path):
        self.u = 1000
        self.idle = 2000
        self.step = 0
        self.fd = os.open(path, os.O_CREAT | os.O_WRONLY | os.O_CLOEXEC, 0o600)

    def publish(self, n):
        self.step += 1
        self.u += 1 if self.step % 2 else 9
        self.idle += 9 if self.step % 2 else 1
        text = "cpu " + str(self.u) + " 0 0 " + str(self.idle) + " 0 0 0 0 0 0\n"
        text += "".join(
            f"cpu{i} {self.u} 0 0 {self.idle} 0 0 0 0 0 0\n" for i in range(n)
        )
        data = (text + "intr " + " " * (4096 - len(text) - 7) + "0\n").encode()
        assert len(data) == 4096
        t = time.monotonic_ns()
        assert os.pwrite(self.fd, data, 0) == len(data)
        return t


parser = argparse.ArgumentParser()
parser.add_argument("out")
parser.add_argument("--blocks", type=int, default=6)
parser.add_argument("--steps", type=int, default=16)
parser.add_argument("--trace", action="store_true")
args = parser.parse_args()
st = Stack(args.out)
rng = random.Random(100561)
stats = Stats(st.out / "stat")


def shot(ev):
    es = read_events(ev)
    pairs = {}
    for typ, ident, when, pres in es:
        if typ == 1:
            pairs[ident] = when
        if typ == 2 and ident in pairs:
            yield (pairs[ident], pres, when)


try:
    pulse = backdrop(st)
    p_cfg = st.out / "dynamic.kdl"
    p_cfg.write_text(scene())
    journal = st.scope.enter_context(
        (st.out / "dynamic.jsonl").open("x", buffering=1, encoding="utf-8")
    )
    for block in range(-1, args.blocks):
        trials = [
            (m, kind) for m in ("new", "face", "old") for kind in ("content", "shape")
        ]
        rng.shuffle(trials)
        for mode, kind in trials:
            name = f"change-{block + 1}-{mode}-{kind}"
            ev, sock, env = envpanel(st, name, hide=mode == "face", trace=args.trace)
            stats.publish(3 if kind == "shape" else 8)
            p = st.launch(
                name,
                [baseline if mode == "old" else native, "run", p_cfg],
                core=BAR_CPU,
                opts=env,
            )
            try:
                wait_for(
                    lambda: (
                        presented(ev)
                        or (
                            p.poll() is not None
                            and (_ for _ in ()).throw(
                                RuntimeError(
                                    (st.out / (name + ".log")).read_text()[-1000:]
                                )
                            )
                        )
                    )
                )
                # Providers can publish an initial counter baseline without percentages.
                time.sleep(0.14)

                def next_(n):
                    previous = len(list(shot(ev)))
                    t = stats.publish(n)

                    def result():
                        rows = list(shot(ev))
                        return (
                            rows[-1]
                            if len(rows) > previous and rows[-1][0] >= t
                            else False
                        )

                    begin, pres, ack = wait_for(result, 2)
                    return (begin - t) / 1e6, (pres - t) / 1e6, (pres - begin) / 1e6

                for i in range(2):
                    next_((24 if i % 2 == 0 else 3) if kind == "shape" else 8)
                before = usage(p.pid)
                n0 = usage(st.n.pid)
                g, _ = gpu(st.n.pid)
                wire0 = wire(st.out / (name + ".log")) if args.trace else {}
                count = len(list(shot(ev)))
                samples = []
                for i in range(args.steps):
                    # Sweep write phase against independent 30ms provider and presentation clocks.
                    time.sleep((0.002, 0.011, 0.020, 0.027)[i % 4])
                    samples.append(
                        next_((24 if i % 2 == 0 else 3) if kind == "shape" else 8)
                    )
                after = usage(p.pid)
                n1 = usage(st.n.pid)
                g1, _ = gpu(st.n.pid)
                wire1 = wire(st.out / (name + ".log")) if args.trace else {}
                counts = {k: wire1[k] - wire0[k] for k in wire0}
                frames = len(list(shot(ev))) - count
                assert frames == args.steps, (frames, args.steps)
                if args.trace:
                    assert counts["attach"] == frames and counts["commits"] == frames
                    assert counts["regions"] == (
                        frames if mode == "new" and kind == "shape" else 0
                    ), (mode, kind, counts)
                rec = dict(
                    block=block,
                    mode=mode,
                    kind=kind,
                    samples=samples,
                    bar_cpu_ms=(after["cpu"] - before["cpu"]) / 1e6,
                    niri_cpu_ms=(n1["cpu"] - n0["cpu"]) / 1e6,
                    niri_gpu_ms={k: (g1[k] - v) / 1e6 for k, v in g.items()},
                    counts=counts,
                    frames=frames,
                )
            finally:
                stop(p)
            journal.write(json.dumps(rec) + "\n")
    print(
        "dynamic batches",
        len((st.out / "dynamic.jsonl").read_text().splitlines()),
        flush=True,
    )
finally:
    os.close(stats.fd)
    st.close()
