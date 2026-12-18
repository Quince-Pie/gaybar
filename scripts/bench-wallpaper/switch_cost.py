#!/usr/bin/env python3
"""Measure cold and resident-cache switches through two complete shipped wallpaper workers."""

import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import statistics
import struct
import subprocess
import threading
import time
from contextlib import ExitStack
from pathlib import Path
from queue import Empty, Queue

from visual import private_session, stage, stop, string


def plan(images, device):
    gpu, output = string(device), string("*")
    rule = (
        struct.pack("<QQII4sBBBBf4x", 0, 1, len(output), len(images), bytes(4), 0, 0, 1, 0, 0.5)
        + output
    )
    for path in images:
        item = string(path)
        rule += struct.pack("<IBBxx", len(item), 0, 0) + item
    return (
        struct.pack("<IIII", 0x32505747, 16 + len(gpu) + len(rule), 1, len(gpu))
        + gpu
        + rule
    )


def state(pid):
    directory = Path(f"/proc/{pid}")
    stat = (directory / "stat").read_text().split(") ", 1)[1].split()
    status = {
        key: int(value.split()[0])
        for key, value in (
            row.split(":", 1) for row in (directory / "status").read_text().splitlines()
        )
        if key
        in (
            "VmRSS",
            "VmHWM",
            "Threads",
            "voluntary_ctxt_switches",
            "nonvoluntary_ctxt_switches",
        )
    }
    status["ticks"] = int(stat[11]) + int(stat[12])
    status["fds"] = len(list((directory / "fd").iterdir()))
    status["children"] = (
        (directory / "task" / str(pid) / "children").read_text().split()
    )
    return status


def percentiles(items):
    return {
        "count": len(items),
        "median": statistics.median(items),
        "p95_nearest_rank": sorted(items)[(len(items) * 95 + 99) // 100 - 1],
    }


def sample(path, worker, sources, extent, a):
    w, h = extent
    with ExitStack() as stack:
        env = private_session(path, a.render_node, stack, a.labwc)
        # Validation is measured independently; keep loader work identical.
        for key in (
            "GAYBAR_WALLPAPER_VALIDATION",
            "VK_LAYER_VALIDATE_SYNC",
            "VK_LOADER_DEBUG",
        ):
            env.pop(key, None)
        control_env = env.copy()
        control_env.pop("WAYLAND_DEBUG")
        cmd = (
            [a.set_mode, str(w), str(h), "1"]
            if a.set_mode
            else [
                a.wlr_randr,
                "--output",
                "HEADLESS-1",
                "--custom-mode",
                f"{w}x{h}@60Hz",
            ]
        )
        subprocess.run(
            cmd, env=control_env, check=True, capture_output=True, timeout=15
        )
        ctl, childfd = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stack.enter_context(ctl)
        stack.enter_context(childfd)
        events = Queue()
        logfile = stack.enter_context((path / "worker.log").open("wb"))
        prefix = ["taskset", "-c", a.cpu] if a.cpu else []
        argv = [*prefix, str(worker), "--serve"]
        started = time.perf_counter_ns()
        worker_proc = subprocess.Popen(
            argv,
            stdin=childfd,
            stderr=subprocess.STDOUT,
            stdout=subprocess.PIPE,
            env=env,
        )
        childfd.close()
        stack.callback(stop, worker_proc)

        def monitor():
            for line in worker_proc.stdout:
                when = time.perf_counter_ns()
                if re.search(rb"wl_surface[#@]\d+\.attach\(wl_buffer", line):
                    events.put(when)
                logfile.write(line)

        reader = threading.Thread(target=monitor, daemon=True)
        reader.start()
        stage(ctl, plan(sources, a.device), path)
        first = (events.get(timeout=45) - started) / 1e6
        # Observe publications after the corresponding timed attachment. Cache
        # encodings can differ between contenders; filenames are opaque.
        cache = path / "cache"
        published = set(cache.rglob("*.rgba"))
        if len(published) != 1:
            raise RuntimeError("first source must own one pixel-cache entry")
        first_file = next(iter(published))
        second_file = None
        before = state(worker_proc.pid)
        time.sleep(a.idle_seconds)
        after = state(worker_proc.pid)
        try:
            events.get_nowait()
        except Empty:
            pass
        else:
            raise RuntimeError("idle worker submitted an additional buffer")
        switches = []
        for index in range(1 + a.warm):
            stamp = time.perf_counter_ns()
            ctl.send(bytes([4]))
            switches.append((events.get(timeout=45) - stamp) / 1e6)
            if index == 0:
                added = set(cache.rglob("*.rgba")) - published
                if len(added) > 1:
                    raise RuntimeError("second source published multiple pixel-cache entries")
                second_file = next(iter(added), first_file)
            time.sleep(0.04)
        final = state(worker_proc.pid)
        ctl.close()
        assert worker_proc.wait(timeout=10) == 0
        reader.join(3)
        worker_proc.stdout.close()
        logfile.flush()
        if [
            int(s)
            for s in re.search(
                rb"damage_buffer\(0, 0, (\d+), (\d+)\)",
                (path / "worker.log").read_bytes(),
            ).groups()
        ] != [w, h]:
            raise RuntimeError("compositor did not configure the requested pixel size")
    if first_file == second_file:
        with sources[0].open("rb") as first_encoded, sources[1].open("rb") as second_encoded:
            if hashlib.file_digest(first_encoded, "sha256").digest() != hashlib.file_digest(second_encoded, "sha256").digest():
                raise RuntimeError("distinct encoded images reused a single pixel-cache result")
    hashes = {}
    for name, image in (("first", first_file), ("second", second_file)):
        if image.stat().st_size != w * h * 4:
            raise RuntimeError(f"unexpected decoded dimensions for {name}")
        with image.open("rb") as file:
            hashes[name] = hashlib.file_digest(file, "sha256").hexdigest()
    return {
        "command": argv,
        "cold_start_ms": first,
        "cold_second_ms": switches[0],
        "hot_ms": switches[1:],
        "idle_seconds": a.idle_seconds,
        "idle_attaches": 0,
        "idle_ticks": after["ticks"] - before["ticks"],
        "initial": before,
        "idle_end": after,
        "final": final,
        "native_rgba_hashes": hashes,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--worker", type=Path, required=True)
    p.add_argument("--baseline-worker", type=Path, required=True)
    p.add_argument("--first", type=Path, required=True)
    p.add_argument("--second", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--extents", nargs="+", default=["2560x2880", "5120x2880"])
    p.add_argument("--cpu", help="CPU affinity list passed to taskset")
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--wlr-randr", default=shutil.which("wlr-randr"))
    p.add_argument(
        "--set-mode", help="alternative executable taking WIDTH HEIGHT SCALE"
    )
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--device", default="discrete")
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--warm", type=int, default=7)
    p.add_argument("--idle-seconds", type=float, default=1)
    a = p.parse_args()
    if not (a.labwc and (a.wlr_randr or a.set_mode)):
        p.error("Labwc and wlr-randr or --set-mode are required")
    if min(a.repeat, a.warm, a.idle_seconds) <= 0:
        p.error("repeat, warm and idle interval must be positive")
    out = a.output.resolve()
    out.mkdir(parents=True)
    sources = [a.first.resolve(), a.second.resolve()]
    workers = {"control": a.baseline_worker.resolve(), "delivered": a.worker.resolve()}
    values = {}
    checks = {}
    result = {
        "inputs": [str(s) for s in sources],
        "cpus": a.cpu,
        "hz": os.sysconf("SC_CLK_TCK"),
        "measurements": values,
    }
    for r in range(a.repeat):
        for i, extent in enumerate(a.extents):
            size = tuple(map(int, extent.split("x")))
            if len(size) != 2 or min(size) < 1:
                p.error("extents must be WIDTHxHEIGHT")
            keys = list(workers)
            if (i + r) % 2:
                keys.reverse()
            for key in keys:
                trial = out / f"{key}-{extent}-{r}"
                data = sample(trial, workers[key], sources, size, a)
                if (
                    checks.setdefault(extent, data["native_rgba_hashes"])
                    != data["native_rgba_hashes"]
                ):
                    raise RuntimeError(
                        f"decoded bytes changed on the equal-quality opaque fixtures at {extent}"
                    )
                record = values.setdefault(extent + "/" + key, {"runs": []})
                record["runs"].append(data)
                runs = record["runs"]
                record["cold_start_ms"] = percentiles(
                    [v["cold_start_ms"] for v in runs]
                )
                record["cold_second_ms"] = percentiles(
                    [v["cold_second_ms"] for v in runs]
                )
                record["hot_ms"] = percentiles([n for v in runs for n in v["hot_ms"]])
                (out / "summary.json").write_text(json.dumps(result, indent=2))
                print(
                    extent,
                    key,
                    r,
                    data["cold_start_ms"],
                    data["cold_second_ms"],
                    statistics.median(data["hot_ms"]),
                    flush=True,
                )


if __name__ == "__main__":
    main()
