#!/usr/bin/env python3
"""Time actual stock app startup, first switch and presented frames in a private compositor."""

import argparse
from contextlib import ExitStack
import json
import math
from pathlib import Path
import shutil
import statistics
import subprocess
import time
from session import child_presenters, kdl, playlist
from switch_cost import state
from visual import private_session, stop


def stamps(path):
    submits, showed, discarded = {}, {}, set()
    if not path.exists():
        return submits, showed, discarded
    complete, _, _ = path.read_text().rpartition("\n")
    for ln in complete.splitlines():
        f = ln.split("\t")
        if f[0] == "submit" and len(f) == 14:
            submits[int(f[2])] = (f[9], float(f[10]), int(f[12]))
        elif f[0] == "presented":
            showed[int(f[2])] = int(f[3]) * 1_000_000_000 + int(f[4])
        elif f[0] == "discarded":
            discarded.add(int(f[2]))
        elif f[0] == "error":
            raise RuntimeError(ln)
        elif f[0] == "clock" and int(f[2]) != time.CLOCK_MONOTONIC:
            raise RuntimeError("fixture requires a monotonic presentation clock")
    return submits, showed, discarded


def wait_present(log, process, phase, min_id=0):
    until = time.monotonic() + 35
    while time.monotonic() < until:
        submits, showed, _ = stamps(log)
        for i, (p, _, _) in submits.items():
            if i > min_id and p in phase and i in showed:
                return i
        if process.poll() is not None:
            raise RuntimeError(f"process exited {process.returncode}; see {log.parent}")
        time.sleep(0.002)
    raise TimeoutError(f"first {phase} after {min_id} at {log.parent}")


def sample(dst, binary, kind, assets, extent, a):
    with ExitStack() as st:
        env = private_session(dst, a.render_node, st, a.labwc)
        for k in (
            "GAYBAR_CONTROL_SOCKET",
            "WAYLAND_DEBUG",
            "GAYBAR_WALLPAPER_VALIDATION",
            "VK_LAYER_VALIDATE_SYNC",
            "VK_LOADER_DEBUG",
        ):
            env.pop(k, None)
        if a.validate:
            env.update(
                GAYBAR_WALLPAPER_VALIDATION="1",
                VK_LAYER_VALIDATE_SYNC="1",
            )
        env["GAYBAR_WALLPAPER_PRESENT_LOG"] = str(dst / "present.tsv")
        if a.phase_library:
            env.update(
                LD_PRELOAD=str(a.phase_library),
                GAYBAR_PIPELINE_PHASES=str(dst / "pipeline.tsv"),
            )
        if a.seed_cache:
            # Give the client a private seeded driver cache; never overwrite files
            # the running compositor may already have mapped.
            seed = dst / "client-driver-cache"
            seed.mkdir()
            found = 0
            for sub in a.seed_cache.iterdir():
                if sub.is_dir() and sub.name in {
                    "mesa_shader_cache",
                    "mesa_shader_cache_db",
                    "radv_builtin_shaders",
                }:
                    shutil.copytree(sub, seed / sub.name)
                    found += 1
            if not found:
                raise RuntimeError("no Mesa shader cache found in seed directory")
            env["MESA_SHADER_CACHE_DIR"] = str(seed)
        w, h = map(int, extent.split("x"))
        if a.set_mode:
            subprocess.run(
                [a.set_mode, str(w), str(h), "1"],
                env=env,
                check=True,
                stdout=subprocess.DEVNULL,
                timeout=10,
            )
        conf = dst / "wallpaper.kdl"
        enabled = kind not in {"static-disabled", "static-single-disabled"}
        selected = (
            assets[:1]
            if kind in {"static-single", "static-single-disabled"}
            else assets
        )
        config = (
            kdl(playlist("*", selected, enabled))
            .replace("1100ms", a.duration)
            .replace("wallpaper {", 'wallpaper device="' + a.device + '" {')
        )
        if a.clear:
            config = config.replace(
                "style=regular appearance=dark motion=lens",
                "style=clear appearance=light motion=sweep",
            ).replace('tint="#29c78f80"', "tint=none")
        if a.fill:
            config = config.replace("fit=stretch", "fit=fill crop=entropy")
        conf.write_text(config)
        log = st.enter_context((dst / "client.log").open("wb"))
        started = time.monotonic_ns()
        host = subprocess.Popen(
            [binary, "run", conf], env=env, stdout=log, stderr=subprocess.STDOUT
        )
        st.callback(stop, host)
        ledger = dst / "present.tsv"
        boot = wait_present(ledger, host, ("boot", "handoff"))
        s, p, _ = stamps(ledger)
        first_row = next(
            f
            for line in ledger.read_text().splitlines()
            if len(f := line.split("\t")) == 14
            and f[0] == "submit"
            and int(f[2]) == boot
        )
        actual_size = tuple(map(int, first_row[7:9]))
        if actual_size != (w, h):
            raise RuntimeError(f"requested {(w, h)}, compositor used {actual_size}")
        assert p[boot] >= s[boot][2] >= started
        (worker,) = child_presenters(host.pid)
        initial = state(worker)
        out = dict(
            boot_submit_ms=(s[boot][2] - started) / 1e6,
            boot_present_ms=(p[boot] - started) / 1e6,
            initial=initial,
            t0=started,
        )
        after = boot
        motions = []
        if not kind.startswith("static"):
            if kind == "settled":
                time.sleep(a.settle)
            for i in range(a.switches):
                t = time.monotonic_ns()
                subprocess.run(
                    [binary, "wallpaper", "next"],
                    env=env,
                    check=True,
                    capture_output=True,
                    timeout=8,
                )
                end = wait_present(ledger, host, ("end",), after)
                s, p, discard = stamps(ledger)
                ids = sorted(
                    j for j in s if after < j <= end and s[j][0] in {"end", "motion"}
                )
                shown = sorted((p[j], j) for j in ids if j in p)
                assert (
                    len(shown) > 1
                    and ids[-1] == end
                    and s[ids[-1]][1] == 1
                    and s[ids[0]][1] < 0.1
                ), (ids, s)
                assert shown[0][0] >= t
                motions.append(
                    dict(
                        next_ns=t,
                        first_submit_ms=(s[ids[0]][2] - t) / 1e6,
                        first_shown_ms=(shown[0][0] - t) / 1e6,
                        end_ms=(p[end] - t) / 1e6,
                        span_ms=(shown[-1][0] - shown[0][0]) / 1e6,
                        count=len(ids),
                        shown=len(shown),
                        discarded=sum(j in discard for j in ids),
                        interval_ms=[
                            (y[0] - x[0]) / 1e6 for x, y in zip(shown, shown[1:])
                        ],
                    )
                )
                after = end
        else:
            time.sleep(0.08)
        out["switches"] = motions
        out["final"] = state(worker)
        stop(host)
        if a.phase_library:
            rows = [
                ln.split("\t")
                for ln in (dst / "pipeline.tsv").read_text().splitlines()
                if ln.split("\t")[0] == str(worker)
            ]
            out["pipeline"] = [
                dict(
                    tid=int(tid),
                    api=api,
                    shader=name,
                    n=int(n),
                    start=int(t) - started,
                    ms=(int(e) - int(t)) / 1e6,
                )
                for _, tid, api, name, n, t, e, status in rows
                if int(status) == 0
            ]
        log.flush()
        text = (dst / "client.log").read_text()
        if "Validation Error" in text or "FATAL:" in text or "VUID-" in text:
            raise RuntimeError(f"validation or runtime error: {dst}")
        (dst / "trial.json").write_text(json.dumps(out, indent=2))
        # Input bytes and digests are checked separately; do not retain per-trial large shaped copies.
        for item in (dst / "cache").rglob("*.rgba"):
            item.unlink()
        return out


def quant(vals):
    if not vals:
        return {}
    return dict(
        n=len(vals),
        p50=statistics.median(vals),
        p95=sorted(vals)[math.ceil(0.95 * len(vals)) - 1],
        max=max(vals),
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", action="append", required=True, metavar="NAME=EXE")
    p.add_argument("--output", type=Path, required=True)
    p.add_argument(
        "--scenarios", nargs="+", default=["static-disabled", "immediate", "settled"]
    )
    p.add_argument(
        "--assets",
        nargs=2,
        default=[
            str(Path(__file__).with_name("fixtures") / x) for x in ("a.png", "b.png")
        ],
    )
    p.add_argument("--extent", default="1280x720")
    p.add_argument("--duration", default="330ms")
    p.add_argument("--settle", type=float, default=1.9)
    p.add_argument("--switches", type=int, default=2)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--device", default="discrete")
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--phase-library", type=Path)
    p.add_argument("--set-mode", type=Path)
    p.add_argument("--seed-cache", type=Path)
    p.add_argument("--validate", action="store_true")
    p.add_argument("--clear", action="store_true")
    p.add_argument("--fill", action="store_true")
    a = p.parse_args()
    ix = [
        (k, Path(v).resolve(strict=True))
        for k, v in (x.split("=", 1) for x in a.binary)
    ]
    out = a.output.resolve()
    out.mkdir(parents=True)
    data = {}
    report = {}
    assets = [str(Path(s).resolve(strict=True)) for s in a.assets]
    for rep in range(a.repeat):
        for n, kind in enumerate(a.scenarios):
            order = ix[(n + rep) % len(ix) :] + ix[: (n + rep) % len(ix)]
            if rep % 2:
                order = order[::-1]
            for key, binary in order:
                row = sample(
                    out / f"{kind}-{key}-{rep}", binary, kind, assets, a.extent, a
                )
                label = kind + "/" + key
                rs = data.setdefault(label, [])
                rs.append(row)
                entry = report.setdefault(label, {})
                for field in ("boot_submit_ms", "boot_present_ms"):
                    entry[field] = quant([r[field] for r in rs])
                if row["switches"]:
                    for i in range(a.switches):
                        for field in (
                            "first_submit_ms",
                            "first_shown_ms",
                            "end_ms",
                            "span_ms",
                        ):
                            entry[f"switch{i + 1}_{field}"] = quant(
                                [r["switches"][i][field] for r in rs]
                            )
                        entry[f"switch{i + 1}_interval_ms"] = quant(
                            [dt for r in rs for dt in r["switches"][i]["interval_ms"]]
                        )
                if "pipeline" in row:
                    entry["pipeline_count"] = [len(r["pipeline"]) - 1 for r in rs]
                    entry["compiler_total_ms"] = quant(
                        [
                            sum(
                                phase["ms"]
                                for phase in r["pipeline"]
                                if phase["api"] != "device"
                            )
                            for r in rs
                        ]
                    )
                (out / "summary.json").write_text(json.dumps(report, indent=2))
                print(
                    label,
                    rep,
                    round(row["boot_present_ms"], 1),
                    [round(i["first_shown_ms"], 1) for i in row["switches"]],
                    flush=True,
                )


if __name__ == "__main__":
    main()
