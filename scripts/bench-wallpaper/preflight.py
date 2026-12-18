#!/usr/bin/env python3
"""Exercise public preflight routing and child deadlines, and time complete CLI checks."""

import argparse
import json
import math
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import time

from session import kdl, playlist

HERE = Path(__file__).resolve().parent


def bundle(package, target, helpers):
    source = package.resolve(strict=True) / "libexec/gaybar"
    target.mkdir()
    shutil.copy2(source / "gaybar", target / "gaybar")
    for item in helpers:
        if item.is_dir():
            shutil.copytree(item, target / item.name)
        else:
            (target / item.name).symlink_to(item)
    return target / "gaybar"


def check(binary, config, *options, success=True, message=None, env=None):
    result = subprocess.run(
        [binary, "check", config, *options], capture_output=True, text=True, env=env, timeout=12
    )
    output = result.stdout + result.stderr
    if (result.returncode == 0) != success or (message and message not in output):
        raise AssertionError((binary, config, options, result.returncode, output))
    return output


def stopped_helper(binary, member, config, env, observe_control=False, options=("--timeout", "150ms")):
    helper = binary.parent / member
    original = helper.readlink()
    marker = binary.parent / (member + ".pid")
    marker.unlink(missing_ok=True)
    helper.unlink()
    helper.write_text("#!/bin/sh\nprintf '%s\\n' \"$$\" > " + shlex.quote(str(marker))
                      + '\nkill -STOP "$$"\nexit 77\n')
    helper.chmod(0o700)
    pidfd = None
    started = time.monotonic()
    try:
        with subprocess.Popen([binary, "check", config, *options],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env) as client:
            try:
                while not marker.is_file() or not marker.stat().st_size:
                    if client.poll() is not None or time.monotonic() - started > 5:
                        raise AssertionError(("helper never entered", member, client.communicate()))
                    time.sleep(0.002)
                pidfd = os.pidfd_open(int(marker.read_text()))
                if observe_control:
                    try:
                        client.wait(timeout=0.45)
                    except subprocess.TimeoutExpired:
                        signal.pidfd_send_signal(pidfd, signal.SIGCONT)
                    else:
                        raise AssertionError("control did not reproduce its extended deadline")
                stdout, stderr = client.communicate(timeout=2)
                if client.returncode == 0:
                    raise AssertionError((stdout, stderr))
                try:
                    signal.pidfd_send_signal(pidfd, 0)
                except ProcessLookupError:
                    pass
                else:
                    raise AssertionError(("probe child was not reaped", member))
                return round((time.monotonic() - started) * 1000, 3)
            finally:
                if pidfd is not None:
                    try:
                        signal.pidfd_send_signal(pidfd, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                if client.poll() is None:
                    client.kill()
    finally:
        if pidfd is not None:
            os.close(pidfd)
        helper.unlink()
        helper.symlink_to(original)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--package", required=True, type=Path)
    p.add_argument("--baseline-package", type=Path, help="preceding eager preflight package")
    p.add_argument("--output", required=True, type=Path)
    p.add_argument("--repeat", type=int, default=15, help="zero runs functional checks only")
    p.add_argument("--cpu", type=int)
    p.add_argument("--strace", type=Path)
    a = p.parse_args()
    if a.repeat < 0:
        p.error("repeat must be nonnegative")
    if a.cpu is not None:
        os.sched_setaffinity(0, {a.cpu})
    out = a.output.resolve()
    out.mkdir()
    cache = out / "cache"
    cache.mkdir(mode=0o700)
    env = dict(os.environ, XDG_CACHE_HOME=str(cache), LC_ALL="C")
    installed = a.package.resolve() / "libexec/gaybar"
    source = HERE / "fixtures/a.png"
    valid = out / "valid.kdl"
    rule = playlist("*", [source])
    valid.write_text(kdl(rule))
    minimal = bundle(a.package, out / "minimal",
                     [installed / "gaybar-configure", installed / "gaybar-wallpaper"])
    check(minimal, valid, message="1 bundle helper", env=env)
    assert not (cache / "gaybar/aot").exists()
    missing = out / "missing.kdl"
    missing.write_text(kdl(playlist("*", [out / "missing.png"])))
    check(minimal, missing, success=False, message="wallpaper image preflight failed", env=env)
    check(minimal, missing, "--allow-missing-files", env=env)
    invalid = out / "broken.png"
    invalid.write_bytes(b"not an image")
    missing.write_text(kdl(playlist("*", [invalid])))
    check(minimal, missing, "--allow-missing-files", success=False, env=env)
    combined = out / "combined.kdl"
    combined.write_text(kdl(rule, bar="clock"))
    check(minimal, combined, success=False, message="missing gaybar-render", env=env)
    output = {"stopped_wallpaper_ms": stopped_helper(minimal, "gaybar-wallpaper", valid, env)}
    calendar = (HERE.parents[1] / "examples/datetime.kdl").read_text()
    provider_start = 'scope=global start=on-demand {\n'
    assert calendar.count(provider_start) == 1
    provider = out / "declared.kdl"
    provider.write_text(calendar.replace(provider_start, provider_start
                                         + '    limits { startup_timeout "2s"; }\n'))
    packs = [("delivered", a.package)]
    if a.baseline_package:
        packs.append(("control", a.baseline_package))
    hosts = {}
    for key, package in packs:
        # The timed host differs. Every worker, image and module is identical.
        host = bundle(package, out / key, [w for w in installed.iterdir() if w.name != "gaybar"])
        hosts[key] = host
        output[key + "_stopped_compiler_ms"] = stopped_helper(
            host, "gaybar-compiler", provider,
            env, observe_control=key == "control")
        if key == "delivered":
            short = out / "short.kdl"
            short.write_text(provider.read_text().replace('startup_timeout "2s"', 'startup_timeout "150ms"'))
            output["declared_stopped_compiler_ms"] = stopped_helper(host, "gaybar-compiler", short, env,
                                                                     options=())
        if a.strace:
            trace = out / (key + ".trace")
            subprocess.run([a.strace, "-o", trace, "-e",
                            "trace=poll,ppoll,epoll_wait,epoll_pwait,io_uring_enter,waitid",
                            host, "check", valid], env=env, check=True, capture_output=True)
            rows = trace.read_text().splitlines()
            output[key + "_syscalls"] = {
                call: sum(row.startswith(call + "(") for row in rows)
                for call in ("poll", "ppoll", "epoll_wait", "epoll_pwait", "io_uring_enter", "waitid")
            }
    samples = {key: [] for key in hosts}
    for i in range(a.repeat + 2 if a.repeat else 0):
        for key in (reversed(hosts) if i % 2 else hosts):
            start = time.monotonic_ns()
            check(hosts[key], valid, env=env)
            elapsed = (time.monotonic_ns() - start) / 1e6
            if i >= 2:
                samples[key].append(elapsed)
    if a.repeat:
        output["whole_check_ms"] = {
            key: {label: sorted(values)[math.ceil(len(values) * q) - 1]
                  for label, q in [("p50", 0.5), ("p95", 0.95)]}
            for key, values in samples.items()
        }
    (out / "results.json").write_text(json.dumps(dict(output, samples=samples), indent=2) + "\n")
    print(json.dumps(output, indent=2))


if __name__ == "__main__":
    main()
