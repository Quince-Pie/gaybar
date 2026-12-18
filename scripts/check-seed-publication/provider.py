"""Exercise disk admission, progress and rollback using an actual FUSE READ barrier."""

import argparse
from contextlib import ExitStack
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import subprocess
import time


def declarations(seed, destination, timeout="5s", second=False):
    disk = f'''        disk kind=block {{
            config {{
                path "{destination}"
                seed "{seed}"
                writable #true
                chunk_bytes 4096
            }}
        }}
'''
    if second:
        disk += '        other kind=block { config path="guest/other.img" seed="fast.img" writable=#true chunk_bytes=4096; }\n'
    return f'''schema 1
runtime renderer=skia-software-sdr
provider memory module="memory.wasm" scope=global start=on-demand {{
    imports bar.monotonic_ns
    config interval="1s"
    limits startup_timeout="{timeout}"
    grants {{
{disk}        stats kind=snapshot {{ config path="/proc/meminfo" max_bytes="1MiB"; }}
        schedule kind=timer {{ config minimum_period="100ms"; }}
    }}
}}
view main layout=row {{ text {{ source provider=memory table=summary row=0; parts {{ - column=used format=iec fallback=missing; }}; }}; }}
output view=main color_policy=compositor-default
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("binary", type=Path)
    p.add_argument("server", type=Path)
    p.add_argument("directory", type=Path)
    p.add_argument(
        "case",
        choices=(
            "success",
            "timeout",
            "shutdown",
            "parallel",
            "helper-death",
            "origins",
            "source-read",
        ),
    )
    opts = p.parse_args()
    here = Path(__file__).resolve().parent
    spec = importlib.util.spec_from_file_location(
        "aot_session", here.parent / "bench-aot-cache/session.py"
    )
    helpers = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helpers)
    out = opts.directory.resolve()
    if len(os.fsencode(out / "runtime/gaybar/control.sock")) >= 108:
        p.error("choose a short temporary directory for the Unix control socket")
    out.mkdir()
    for name in ("runtime", "backing", "mount", "gate", "lab", "cache"):
        (out / name).mkdir(mode=0o700)
    (out / "lab/rc.xml").write_text("<labwc_config/>\n")
    source = out / "backing/source"
    source.write_bytes(bytes(4096) + b"seed" + bytes(4092))
    (out / "fast.img").write_bytes(b"fast" + bytes(4092))
    binary = opts.binary.resolve(strict=True)
    shutil.copyfile(binary.parent / "modules/memory.wasm", out / "memory.wasm")
    config = out / "config.kdl"
    config.write_text(helpers.source_without_providers())
    env = os.environ.copy()
    for key in (
        "DISPLAY",
        "WAYLAND_DISPLAY",
        "WAYLAND_SOCKET",
        "GAYBAR_CONTROL_SOCKET",
        "NIRI_SOCKET",
        "SWAYSOCK",
        "I3SOCK",
        "LABWC_PID",
    ):
        env.pop(key, None)
    env.update(
        XDG_RUNTIME_DIR=str(out / "runtime"),
        XDG_CACHE_HOME=str(out / "cache"),
        XDG_CONFIG_HOME=str(out / "lab"),
        LABWC_UPDATE_ACTIVATION_ENV="0",
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS="1",
        WLR_RENDERER="pixman",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
    )
    case = opts.case
    with ExitStack() as stack:

        def start(cmd, name, child_env=None):
            log = stack.enter_context((out / (name + ".log")).open("wb"))
            job = subprocess.Popen(
                cmd, env=child_env, stdout=log, stderr=subprocess.STDOUT
            )
            stack.callback(helpers.stop, job)
            return job

        mount = out / "mount"
        server = start(
            [opts.server, mount, out / "backing", out / "gate", "/source", "read"],
            "fuse",
        )

        def mounted():
            if server.poll() is not None:
                raise RuntimeError((out / "fuse.log").read_text())
            return os.path.ismount(mount)

        helpers.wait(mounted)
        stack.callback(lambda: subprocess.run(["fusermount3", "-u", mount], check=True))
        os.mkfifo(out / "gate/release", 0o600)
        pipe = os.open(out / "gate/release", os.O_RDWR | os.O_CLOEXEC)
        stack.callback(os.close, pipe)

        def release():
            os.write(pipe, b"R")

        start(["labwc", "-C", out / "lab"], "wayland", env)
        env["WAYLAND_DISPLAY"] = helpers.wait(
            lambda: next(
                (e.name for e in (out / "runtime").glob("wayland-*") if e.is_socket()),
                None,
            )
        )
        host = start([binary, "run", config], "host", env)

        def inspect():
            cmd = subprocess.run(
                [binary, "inspect", "--json", "status"],
                env=env,
                timeout=2,
                capture_output=True,
            )
            return json.loads(cmd.stdout)["status"] if cmd.returncode == 0 else None

        baseline = helpers.wait(inspect)

        def reload():
            job = subprocess.Popen(
                [binary, "reload", "--wait", "--timeout", "10s"],
                env=env,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            stack.callback(helpers.stop, job)
            return job

        def check_origin(contents, field):
            # Byte ranges come from the public rejected-reload diagnostic.
            log = (out / "host.log").read_text()
            hits = re.findall(r"reload \d+ rejected at .+?:(\d+)-(\d+): ", log)
            assert hits, log
            left, right = map(int, hits[-1])
            extracted = contents.encode()[left:right].decode()
            assert extracted.startswith(field + " "), (field, extracted, log)

        target = out / "guest/disk.img"
        if case == "origins":
            marker = out / "marker"
            marker.write_bytes(b"unchanged")
            for name in ("source-link", "target-link"):
                (out / name).symlink_to(marker)
            for seed, dst, field in (
                ("absent", "guest/disk.img", "seed"),
                ("source-link", "guest/disk.img", "seed"),
                ("fast.img", "target-link", "path"),
                ("fast.img", "marker/disk", "path"),
            ):
                text = declarations(seed, dst)
                config.write_text(text)
                job = reload()
                job.communicate(timeout=12)
                assert (
                    job.returncode
                    and inspect()["reload_generation"] == baseline["reload_generation"]
                )
                check_origin(text, field)
                assert marker.read_bytes() == b"unchanged" and not target.exists()
            for seed, dst in (
                (str(out / "fast.img"), "guest/absolute-source.img"),
                ("fast.img", str(out / "guest/absolute-target.img")),
                ("fast.img", "single-component.img"),
            ):
                config.write_text(declarations(seed, dst))
                job = reload()
                outmsg, err = job.communicate(timeout=12)
                assert (
                    job.returncode == 0
                    and (out / dst).read_bytes() == (out / "fast.img").read_bytes()
                ), (outmsg, err)
            print(
                "source and destination diagnostic ranges, absolute and relative roots passed"
            )
            return
        (out / "gate/armed").touch()
        read_error = out / "gate/read-error"
        if case == "source-read":
            read_error.touch()
        text = declarations(
            "mount/source",
            "guest/disk.img",
            "1s" if case == "timeout" else "7s",
            case == "parallel",
        )
        config.write_text(text)
        pending = reload()
        stack.callback(release)

        def held():
            f = out / "gate/blocker"
            if f.exists() and f.stat().st_size:
                return int(f.read_text().split()[0])
            if pending.poll() is not None:
                raise RuntimeError(pending.communicate())

        pid = helpers.wait(held)
        exe = os.readlink(f"/proc/{pid}/exe")
        t = time.monotonic_ns()
        during = inspect()
        elapsed = time.monotonic_ns() - t
        assert (
            during["reload_pending"]
            and during["reload_generation"] == baseline["reload_generation"]
        )
        assert (
            elapsed < 400_000_000
            and Path(exe).name == "gaybar-prepare"
            and pid != host.pid
            and not target.exists()
        )
        pidfd = os.pidfd_open(pid)
        stack.callback(os.close, pidfd)
        if case == "parallel":
            helpers.wait(lambda: (out / "guest/other.img").is_file(), 2)
            assert (out / "guest/other.img").read_bytes() == (
                out / "fast.img"
            ).read_bytes()
        elif case == "timeout":
            assert pending.wait(timeout=3) != 0 and inspect()
        elif case == "shutdown":
            host.send_signal(signal.SIGTERM)
            time.sleep(0.25)
        elif case == "helper-death":
            signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            assert inspect()
        child_before_release = bool(select.select([pidfd], [], [], 0)[0])
        release()
        msg, err = pending.communicate(timeout=10)
        result = dict(
            case=case,
            host=host.pid,
            helper=pid,
            inspect_ns=elapsed,
            child_exited_before_release=child_before_release,
            result=pending.returncode,
            stdout=msg,
            stderr=err,
            destination_exists=target.exists(),
        )
        print(json.dumps(result))
        (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        if case in ("success", "parallel"):
            assert (
                pending.returncode == 0
                and target.read_bytes() == source.read_bytes()
                and inspect()
            )
        elif case == "shutdown":
            assert (
                host.wait(timeout=4) in (0, -signal.SIGTERM, 128 + signal.SIGTERM)
                and not target.exists()
            )
        else:
            assert (
                pending.returncode
                and not target.exists()
                and inspect()["reload_generation"] == baseline["reload_generation"]
            )
            if case == "source-read":
                check_origin(text, "seed")
                read_error.unlink()
            config.write_text(declarations("mount/source", "guest/disk.img"))
            retry = reload()
            msg, err = retry.communicate(timeout=12)
            assert (
                retry.returncode == 0 and target.read_bytes() == source.read_bytes()
            ), (msg, err)


if __name__ == "__main__":
    main()
