#!/usr/bin/env python3
"""Exercise bar renderer activation, retirement and recovery on an isolated Wayland session."""

import argparse
from contextlib import ExitStack
from io import BytesIO
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
from PIL import Image, ImageChops
from session import child_presenters, kdl, playlist, wait
from visual import stop


def private_bundle(source, target):
    source = source.resolve()
    if not (source.parent / "gaybar-gpu-prepare").is_file():
        raise ValueError(
            "supply the installed Gaybar executable from its libexec bundle"
        )
    target.mkdir()
    for member in source.parent.iterdir():
        if member.name == "modules":
            (target / "modules").mkdir()
            shutil.copy2(member / "datetime.wasm", target / "modules/datetime.wasm")
        elif member == source:
            shutil.copy2(member, target / member.name)
        else:
            (target / member.name).symlink_to(
                member, target_is_directory=member.is_dir()
            )
    return target / source.name


def processes(pid):
    result, pending = [], [pid]
    while pending:
        root = Path(f"/proc/{pending.pop()}")
        try:
            name = (root / "exe").resolve(strict=True).name
            threads = {}
            for task in (root / "task").iterdir():
                try:
                    threads[task.name] = (task / "comm").read_text().strip()
                    pending.extend(map(int, (task / "children").read_text().split()))
                except FileNotFoundError:
                    continue
            fds = {}
            for fd in (root / "fd").iterdir():
                try:
                    fds[fd.name] = os.readlink(fd)
                except FileNotFoundError:
                    continue
            memory = {}
            for row in (root / "smaps_rollup").read_text().splitlines():
                fields = row.split()
                if len(fields) == 3 and fields[2] == "kB":
                    memory[fields[0].removesuffix(":")] = int(fields[1])
            result.append(
                dict(
                    pid=int(root.name),
                    name=name,
                    fds=fds,
                    threads=threads,
                    rss_kib=memory["Rss"],
                    pss_kib=memory["Pss"],
                    private_kib=memory["Private_Clean"] + memory["Private_Dirty"],
                )
            )
        except FileNotFoundError:
            continue
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument(
        "--output", type=Path, required=True, help="new directory on a local filesystem"
    )
    parser.add_argument("--render-node", default="/dev/dri/renderD128")
    parser.add_argument("--labwc", default=shutil.which("labwc"))
    parser.add_argument("--grim", default=shutil.which("grim"))
    parser.add_argument("--wtype", default=shutil.which("wtype"))
    parser.add_argument(
        "--hotkey", help="alternative helper accepting add/remove for F9/F10"
    )
    args = parser.parse_args()
    if not args.labwc or not args.grim or not (args.hotkey or args.wtype):
        parser.error("labwc, grim and either wtype or --hotkey are required")
    if os.geteuid() == 0:
        parser.error(
            "run as an unprivileged user to exercise cache permission failures"
        )
    out = args.output.resolve()
    out.mkdir(parents=True)
    for child in ("runtime", "cache", "config"):
        (out / child).mkdir(mode=0o700)
    cache = out / "cache/gaybar"
    cache.mkdir(mode=0o500)
    binary = private_bundle(args.binary, out / "bundle")
    helper = binary.parent / "gaybar-gpu-prepare"
    original = os.readlink(helper)
    failing = out / "failed-worker"
    failing.write_text(f"#!{sys.executable}\nraise SystemExit(1)\n")
    failing.chmod(0o755)
    red, blue = (255, 0, 0), (0, 0, 255)
    for name, color in (("red", red), ("blue", blue)):
        Image.new("RGB", (24, 16), color).save(out / f"{name}.png")
    (out / "config/rc.xml").write_text(
        '<labwc_config><keyboard><keybind key="F9"><action name="VirtualOutputAdd" output_name="GAYBAR-HOT"/></keybind>'
        '<keybind key="F10"><action name="VirtualOutputRemove" output_name="GAYBAR-HOT"/></keybind></keyboard></labwc_config>\n'
    )
    env = {
        k: v
        for k, v in os.environ.items()
        if k
        not in {
            "DISPLAY",
            "WAYLAND_DISPLAY",
            "WAYLAND_SOCKET",
            "NIRI_SOCKET",
            "LABWC_PID",
            "GAYBAR_CONTROL_SOCKET",
            "SWAYSOCK",
            "I3SOCK",
        }
    }
    env.update(
        LC_ALL="C",
        XDG_RUNTIME_DIR=str(out / "runtime"),
        XDG_CONFIG_HOME=str(out / "config"),
        XDG_CACHE_HOME=str(out / "cache"),
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
        LABWC_UPDATE_ACTIVATION_ENV="0",
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS="2",
        WLR_RENDERER="vulkan",
        WLR_RENDER_DRM_DEVICE=args.render_node,
    )
    rules = [playlist("HEADLESS-1", ["red.png"]), playlist("*", ["blue.png"])]
    pure = kdl(*rules)
    combo = kdl(*rules, bar="lifetime")
    hot_only = combo.replace(
        "edge=top color_policy=compositor-default\n",
        'edge=top color_policy=compositor-default { match name="GAYBAR-HOT" }\n',
    )
    assert combo != hot_only
    provider = """provider clock module="bundle:modules/datetime.wasm" scope=global start=eager {
        imports bar.calendar
        grants {
            time kind=clock { config allocation_bytes="8KiB" timezone=#true locale=#true; }
            frames kind=frame { config allocation_bytes="1MiB" max_bytes="64KiB"; }
        }
        config sampling=frame work=8 retry_interval="1s" {
            calendar first_day=locale header_pattern="LLLL yyyy"
            formats { local pattern="HH:mm" text_bytes="64B"; }
        }
    }
"""
    file = out / "wallpaper.kdl"

    def write_config(source):
        candidate = file.with_suffix(".next")
        candidate.write_text(source)
        candidate.replace(file)

    def call(*cmd, success=True):
        result = subprocess.run(
            [binary, *cmd], env=env, text=True, capture_output=True, timeout=20
        )
        if (result.returncode == 0) != success:
            raise RuntimeError(
                f"{cmd} returned {result.returncode}, {result.stdout}{result.stderr}"
            )
        return result

    def reload(source, success=True):
        write_config(source)
        return call("reload", "--wait", success=success)

    def set_helper(path):
        helper.unlink(missing_ok=True)
        if path is not None:
            helper.symlink_to(path)

    def visible(output, background, bar):
        shot = subprocess.run(
            [args.grim, "-o", output, "-"], env=env, capture_output=True, timeout=5
        )
        if shot.returncode:
            return False
        with Image.open(BytesIO(shot.stdout)) as im:
            rgb = im.convert("RGB")
        if rgb.getpixel((rgb.width // 3, rgb.height // 3)) != background:
            return False
        strip = rgb.crop((0, 0, rgb.width, 32))
        return (
            bool(
                ImageChops.difference(
                    strip, Image.new("RGB", strip.size, background)
                ).getbbox()
            )
            == bar
        )

    def hot(what):
        argv = (
            [args.hotkey, what]
            if args.hotkey
            else [args.wtype, "-k", "F9" if what == "add" else "F10"]
        )
        subprocess.run(argv, env=env, check=True, timeout=5)

    def compositor_gone():
        return (
            subprocess.run(
                [args.grim, "-o", "GAYBAR-HOT", "-"],
                env=env,
                capture_output=True,
                timeout=5,
            ).returncode
            != 0
        )

    samples, checks = {}, []
    with ExitStack() as stack:
        stack.callback(cache.chmod, 0o700)
        stack.callback(set_helper, original)
        slog = stack.enter_context((out / "labwc.log").open("wb"))
        server = subprocess.Popen(
            [args.labwc, "-C", out / "config"],
            env=env,
            stdout=slog,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, server)
        sock = wait(
            lambda: next(
                (p for p in (out / "runtime").glob("wayland-*") if p.is_socket()), None
            )
        )
        env["WAYLAND_DISPLAY"] = sock.name
        write_config(pure)
        log = out / "gaybar.log"
        stream = stack.enter_context(log.open("wb"))
        host = subprocess.Popen(
            [binary, "run", file],
            env=env
            | dict(
                WAYLAND_DEBUG="client",
                GAYBAR_WALLPAPER_VALIDATION="1",
                VK_LAYER_VALIDATE_SYNC="1",
            ),
            stdout=stream,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, host)
        wait(lambda: visible("HEADLESS-1", red, False), 60)
        wait(lambda: visible("HEADLESS-2", blue, False), 60)
        incarnation = child_presenters(host.pid)
        assert len(incarnation) == 1

        def renderers():
            return [
                s
                for s in processes(host.pid)
                if s["name"] in {"gaybar-gpu-prepare", "gaybar-render"}
            ]

        def healthy():
            assert host.poll() is None and child_presenters(host.pid) == incarnation
            call("inspect", "status", "--json")

        def snapshot(label):
            healthy()
            samples[label] = processes(host.pid)
            (out / "processes.json").write_text(json.dumps(samples, indent=2) + "\n")

        def pure_frame():
            wait(lambda: visible("HEADLESS-1", red, False))
            wait(lambda: visible("HEADLESS-2", blue, False))
            wait(lambda: not renderers())

        def combined_frame():
            wait(lambda: visible("HEADLESS-1", red, True))
            wait(lambda: visible("HEADLESS-2", blue, True))
            assert len(renderers()) == 1

        pure_frame()
        snapshot("pure-first")
        reload("schema {", False)
        denied = reload(pure + provider, False)
        assert "Permission denied" in denied.stdout + denied.stderr, (
            denied.stdout,
            denied.stderr,
        )
        pure_frame()
        assert not (cache / "aot").exists()
        snapshot("pure-after-provider-denied")
        cache.chmod(0o700)
        reload(pure + provider)
        wait(lambda: any((cache / "aot").glob("*.gba")))
        assert "clock" in call("inspect", "providers", "--json").stdout
        pure_frame()
        snapshot("pure-with-eager-provider")
        reload(pure)
        checks.append(
            "Pure wallpaper starts with an unavailable AOT cache. The eager provider starts after permission repair."
        )
        reload(hot_only)
        pure_frame()
        snapshot("unmatched-output")
        set_helper(failing)
        before = log.stat().st_size
        hot("add")
        wait(lambda: visible("GAYBAR-HOT", blue, False))
        wait(lambda: b"bar renderer failed" in log.read_bytes()[before:])
        healthy()
        pure_frame()
        set_helper(original)
        reload(hot_only)
        wait(lambda: visible("GAYBAR-HOT", blue, True))
        snapshot("hot-after-repair")
        hot("remove")
        wait(compositor_gone)
        pure_frame()
        snapshot("last-hot-view-removed")
        checks.append(
            "A failed first hotplug bar preserves both wallpapers. Reloading the same file starts the repaired bar."
        )
        reload(pure)
        for implementation in (None, failing):
            set_helper(implementation)
            reload(combo, False)
            pure_frame()
            healthy()
        set_helper(original)
        checks.append(
            "A missing executable and a failed handshake each reject an unpublished bar and preserve the incumbent."
        )
        marker, fifo = out / "started", out / "hold"
        os.mkfifo(fifo, 0o600)
        delayed = out / "delayed-worker"
        delayed.write_text(
            "#!"
            + sys.executable
            + "\nfrom pathlib import Path\n"
            + f"Path({str(marker)!r}).touch()\n"
            + f"open({str(fifo)!r}, 'rb', buffering=0).read(1)\n"
        )
        delayed.chmod(0o755)
        set_helper(delayed)
        write_config(combo)
        waiting = subprocess.Popen(
            [binary, "reload", "--wait"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        stack.callback(stop, waiting)
        wait(marker.exists)
        reload(pure)
        waiting.communicate(timeout=10)
        assert waiting.returncode == 0, waiting.returncode
        set_helper(original)
        pure_frame()
        snapshot("after-superseded-worker")
        checks.append(
            "A newer wallpaper-only reload retires the pending first renderer. The incumbent continues serving."
        )
        reload(combo)
        combined_frame()
        snapshot("combined-first")
        old = renderers()[0]["pid"]
        os.kill(old, signal.SIGKILL)
        pure_frame()
        healthy()
        reload(combo)
        combined_frame()
        assert renderers()[0]["pid"] != old
        snapshot("recovered-established-bars")
        reload(pure)
        reload(combo)
        combined_frame()
        reload(pure)
        pure_frame()
        snapshot("pure-final")
        checks.append(
            "An established renderer exits, both bars release, and reloading restores them alongside the same wallpaper process."
        )
        stop(host)
        wait(lambda: all(not Path(f"/proc/{pid}").exists() for pid in incarnation))
    (out / "checks.json").write_text(json.dumps(checks, indent=2) + "\n")
    print("\n".join(checks))


if __name__ == "__main__":
    main()
