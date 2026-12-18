#!/usr/bin/env python3
"""Exercise cache admission against a gated FUSE lookup on a private headless bar."""

import argparse
from contextlib import ExitStack
import ctypes
import hashlib
import json
import struct
import os
from pathlib import Path
import shutil
import signal
import subprocess as sp
import time


def wait(f, seconds=12):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        v = f()
        if v:
            return v
        time.sleep(0.015)
    raise TimeoutError(str(f))


def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=4)
        except sp.TimeoutExpired:
            p.kill()
            p.wait()


def source_without_providers():
    return (
        "schema 1\nruntime renderer=skia-software-sdr\n"
        'view main layout=row { text "No providers"; }\n'
        "output view=main height=32 edge=top color_policy=compositor-default\n"
    )


def long_prefix(out, mount):
    base = out / "long"
    base.mkdir()
    fd = os.open(base, os.O_DIRECTORY)
    names = []
    try:
        for ix in range(190):
            name = f"{ix:03}-twenty-byte-directory"
            os.mkdir(name, 0o700, dir_fd=fd)
            child = os.open(name, os.O_DIRECTORY, dir_fd=fd)
            os.close(fd)
            fd = child
            names.append(name)
        os.symlink(mount, "cache", dir_fd=fd)
    finally:
        os.close(fd)
    return str(base) + "/" + "/".join(names) + "/cache"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--server", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument(
        "--case",
        choices=(
            "admission",
            "shutdown",
            "foreign",
            "mode",
            "symlink",
            "long",
            "native-cache",
            "collision",
            "missing",
            "home",
        ),
        default="admission",
    )
    p.add_argument("--expect", choices=("responsive", "blocked"))
    p.add_argument("--delay", type=float, default=0.4)
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir()
    paths = {k: out / k for k in ("runtime", "config", "backing", "mount", "gate")}
    for q in paths.values():
        q.mkdir(mode=0o700)
    backend = paths["backing"]
    mount = paths["mount"]
    ctl = paths["gate"]
    target = {
        "native-cache": "/cache-root",
        "home": "/.cache/gaybar/aot",
        "missing": "/first/second/cache/gaybar/aot",
    }.get(a.case, "/gaybar/aot")
    real_cache = out / "native-cache"
    real_cache.mkdir(mode=0o700)
    if a.case == "native-cache":
        (backend / "cache-root").symlink_to(real_cache)
    actual = {
        "native-cache": real_cache,
        "home": backend / ".cache",
        "missing": backend / "first/second/cache",
    }.get(a.case, backend)
    xdg = (
        long_prefix(out, mount)
        if a.case == "long"
        else str(mount / "cache-root")
        if a.case == "native-cache"
        else str(mount / "first/second/cache")
        if a.case == "missing"
        else str(mount)
    )
    if a.case in ("foreign", "mode", "symlink", "collision"):
        (backend / "gaybar").mkdir(mode=0o700)
        if a.case == "collision":
            (backend / "gaybar/aot").write_bytes(b"private-name collision")
            (backend / "gaybar/aot-other").write_bytes(b"independent entry")
        elif a.case == "symlink":
            (backend / "decoy").mkdir(mode=0o700)
            (backend / "gaybar/aot").symlink_to("../decoy")
        else:
            (backend / "gaybar/aot").mkdir(mode=0o700)
            if a.case == "mode":
                (backend / "gaybar/aot").chmod(0o750)
            else:
                (ctl / "foreign-owner").touch()
    (paths["config"] / "rc.xml").write_text("<labwc_config/>\n")
    env = os.environ.copy()
    for k in (
        "DISPLAY",
        "WAYLAND_DISPLAY",
        "WAYLAND_SOCKET",
        "GAYBAR_CONTROL_SOCKET",
        "NIRI_SOCKET",
        "SWAYSOCK",
        "I3SOCK",
        "LABWC_PID",
    ):
        env.pop(k, None)
    env.update(
        XDG_RUNTIME_DIR=str(paths["runtime"]),
        XDG_CACHE_HOME=xdg,
        XDG_CONFIG_HOME=str(paths["config"]),
        LABWC_UPDATE_ACTIVATION_ENV="0",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS="1",
        WLR_RENDERER="pixman",
    )
    if a.case == "home":
        env.pop("XDG_CACHE_HOME", None)
        env["HOME"] = str(mount)
    file = out / "config.kdl"
    file.write_text(source_without_providers())
    with ExitStack() as stack:
        flog = stack.enter_context((out / "fuse.log").open("wb"))
        fuse = sp.Popen(
            [a.server, mount, backend, ctl, target], stdout=flog, stderr=sp.STDOUT
        )
        stack.callback(stop, fuse)

        def mounted():
            if fuse.poll() is not None:
                raise RuntimeError((out / "fuse.log").read_text())
            return os.path.ismount(mount)

        wait(mounted)
        unmount = shutil.which("fusermount3")

        def detach():
            sp.run([unmount, "-u", str(mount)], check=True)

        stack.callback(detach)
        os.mkfifo(ctl / "release", 0o600)
        go = os.open(ctl / "release", os.O_RDWR | os.O_CLOEXEC)
        stack.callback(os.close, go)

        def release():
            os.write(go, b"R")

        cfile = stack.enter_context((out / "compositor.log").open("wb"))
        comp = sp.Popen(
            [shutil.which("labwc"), "-C", paths["config"]],
            env=env,
            stdout=cfile,
            stderr=sp.STDOUT,
        )
        stack.callback(stop, comp)
        env["WAYLAND_DISPLAY"] = wait(
            lambda: next(
                (v.name for v in paths["runtime"].glob("wayland-*") if v.is_socket()),
                None,
            )
        )
        hlog = stack.enter_context((out / "host.log").open("wb"))
        host = sp.Popen([a.binary, "run", file], env=env, stdout=hlog, stderr=sp.STDOUT)
        stack.callback(stop, host)
        inspect = [a.binary, "inspect", "--json", "status"]

        def status():
            return (
                sp.run(
                    inspect, env=env, stdout=sp.DEVNULL, stderr=sp.DEVNULL, timeout=1
                ).returncode
                == 0
            )

        wait(status)
        initial = not (actual / "gaybar/aot").exists()
        if a.case in ("admission", "shutdown", "long"):
            assert initial
        (ctl / "armed").touch()
        work = (
            (a.repo / "examples/software.kdl")
            .read_text()
            .replace("color_policy=sdr-managed", "color_policy=compositor-default")
        )
        file.write_text(work)
        reload = sp.Popen(
            [a.binary, "reload", "--wait"],
            env=env,
            stdout=sp.PIPE,
            stderr=sp.PIPE,
            text=True,
        )
        stack.callback(stop, reload)
        stack.callback(release)
        block = ctl / "blocker"

        def blocked():
            if block.exists():
                return block.read_text().strip()
            if reload.poll() is not None:
                _, error = reload.communicate()
                raise RuntimeError("reload returned before its cache request: " + error)

        who = wait(blocked)
        start = time.monotonic_ns()
        query = sp.Popen(inspect, env=env, stdout=sp.PIPE, stderr=sp.PIPE, text=True)
        stack.callback(stop, query)
        try:
            query.wait(timeout=a.delay)
            early = True
        except sp.TimeoutExpired:
            early = False
        elapsed = (time.monotonic_ns() - start) / 1e6
        if a.case == "shutdown":
            host.send_signal(signal.SIGTERM)
            # Keep the actual kernel target outstanding after stop requests cancellation.
            time.sleep(0.25)
        release()
        _, err = query.communicate(timeout=5)
        _, message = reload.communicate(timeout=16)
        ready = list((actual / "gaybar/aot").glob("*.gba"))
        negative = a.case in ("foreign", "symlink", "mode", "collision")
        post_repair = None
        warm_hits = []
        idle_directory_fds = None
        if negative:
            assert reload.returncode != 0 and not ready and status(), (message, ready)
            if a.case == "foreign":
                (ctl / "foreign-owner").unlink()
            elif a.case == "mode":
                (backend / "gaybar/aot").chmod(0o700)
            elif a.case == "collision":
                assert (
                    backend / "gaybar/aot"
                ).read_bytes() == b"private-name collision"
                assert (
                    backend / "gaybar/aot-other"
                ).read_bytes() == b"independent entry"
                (backend / "gaybar/aot").unlink()
                (backend / "gaybar/aot").mkdir(mode=0o700)
            else:
                assert not list((backend / "decoy").iterdir())
                (backend / "gaybar/aot").unlink()
                (backend / "gaybar/aot").mkdir(mode=0o700)
            repair = sp.run(
                [a.binary, "reload", "--wait"],
                env=env,
                text=True,
                capture_output=True,
                timeout=18,
            )
            post_repair = repair.returncode
            assert not post_repair and (backend / "gaybar/aot").is_dir() and status(), (
                repair.stderr
            )
        elif a.case == "shutdown":
            waited = host.wait(timeout=8)
            assert waited in (0, -signal.SIGTERM, 128 + signal.SIGTERM), waited
        else:
            assert (
                query.returncode == 0
                and reload.returncode == 0
                and (actual / "gaybar/aot").is_dir()
                and status()
            ), (err, message, ready)
            # libfuse's high-level file API cannot publish O_TMPFILE derivatives.
            # The mounted XDG component returns an ordinary ext4 cache in this case.
            if a.case == "native-cache":
                assert len(ready) == 2
                directory = actual / "gaybar/aot"
                baseline = {
                    f.name: (
                        f.stat().st_ino,
                        f.stat().st_mtime_ns,
                        hashlib.sha256(f.read_bytes()).hexdigest(),
                    )
                    for f in ready
                }
                libc = ctypes.CDLL(None, use_errno=True)
                watch = libc.inotify_init1(os.O_CLOEXEC | os.O_NONBLOCK)
                assert watch >= 0
                stack.callback(os.close, watch)
                assert libc.inotify_add_watch(watch, os.fsencode(directory), 0x20) == 1
                file.write_text(source_without_providers())
                sp.run(
                    [a.binary, "reload", "--wait"],
                    env=env,
                    check=True,
                    capture_output=True,
                    timeout=15,
                )
                wanted = directory.stat()

                def holders():
                    count = 0
                    for ref in Path(f"/proc/{host.pid}/fd").iterdir():
                        try:
                            st = ref.stat()
                        except FileNotFoundError:
                            continue
                        count += (st.st_dev, st.st_ino) == (
                            wanted.st_dev,
                            wanted.st_ino,
                        )
                    return count

                wait(lambda: holders() == 1)
                idle_directory_fds = holders()
                file.write_text(work)
                sp.run(
                    [a.binary, "reload", "--wait"],
                    env=env,
                    check=True,
                    capture_output=True,
                    timeout=15,
                )
                observed = set()
                while True:
                    try:
                        data = os.read(watch, 65536)
                    except BlockingIOError:
                        break
                    offset = 0
                    while offset < len(data):
                        _, mask, _, length = struct.unpack_from("=iIII", data, offset)
                        offset += 16
                        if mask & 0x20:
                            observed.add(
                                os.fsdecode(
                                    data[offset : offset + length].rstrip(b"\0")
                                )
                            )
                        offset += length
                warm_hits = sorted(observed.intersection(baseline))
                assert set(warm_hits) == set(baseline)
                for f in ready:
                    ino, touched, digest = baseline[f.name]
                    assert f.stat().st_ino == ino and f.stat().st_mtime_ns >= touched
                    assert hashlib.sha256(f.read_bytes()).hexdigest() == digest
        result = dict(
            host=host.pid,
            requester=who,
            case=a.case,
            xdg_bytes=len(os.fsencode(xdg)),
            barrier_s=a.delay,
            query_finished_before_release=early,
            observation_ms=round(elapsed, 2),
            query_exit=query.returncode,
            reload_exit=reload.returncode,
            post_repair_exit=post_repair,
            ready_files=len(ready),
            warm_hits=warm_hits,
            idle_cache_fds=idle_directory_fds,
            negative_diagnostic=message.strip() if negative else None,
        )
        print(json.dumps(result, sort_keys=True), flush=True)
        (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        if a.expect:
            assert early == (a.expect == "responsive")


if __name__ == "__main__":
    main()
