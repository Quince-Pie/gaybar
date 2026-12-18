#!/usr/bin/env python3
"""Exercise the public Gaybar CLI, wallpaper-only and combined KDL, and real Wayland output hotplug."""

import argparse
from contextlib import ExitStack
from io import BytesIO
import fcntl
import json
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import time
from PIL import Image
from visual import stop


def wait(read, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = read()
        if result:
            return result
        time.sleep(0.04)
    raise TimeoutError(f"Condition timed out after {timeout}s")


def child_presenters(pid):
    result = []
    todo = [pid]
    while todo:
        parent = todo.pop()
        try:
            children = list(
                map(
                    int,
                    Path(f"/proc/{parent}/task/{parent}/children").read_text().split(),
                )
            )
        except FileNotFoundError:
            continue
        for child in children:
            try:
                if "wallpaper" in Path(f"/proc/{child}/exe").resolve(strict=True).name:
                    result.append(child)
            except FileNotFoundError:
                continue
            todo.append(child)
    return sorted(result)


def playlist(name, images, transition=False):
    body = "".join(f' image "{p}" fit=stretch\n' for p in images)
    return (
        f' output "{name}" interval="0s" shuffle=#false gamemode=#false {{\n'
        + body
        + f' transition enabled=#{str(transition).lower()} style=regular appearance=dark motion=lens duration="1100ms" tint="#29c78f80"\n }}\n'
    )


def kdl(*rules, bar=None, device=None):
    extra = (
        ""
        if bar is None
        else (
            "runtime renderer=skia-software-sdr\n"
            + f'view main layout=row {{ text "{bar}"; }}\n'
            + "output view=main height=32 edge=top color_policy=compositor-default\n"
        )
    )
    wallpaper = "wallpaper" if device is None else "wallpaper device=" + json.dumps(device)
    return (
        "schema 1\n"
        + extra
        + (wallpaper + " {\n" + "".join(rules) + "}\n" if rules else "")
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True, help="new directory")
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument(
        "--alternate-device",
        help="valid explicit Vulkan selector for the second presenter",
    )
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--grim", default=shutil.which("grim"))
    p.add_argument("--wtype", default=shutil.which("wtype"))
    p.add_argument(
        "--hotkey", help="alternative helper accepting add/remove for F9/F10"
    )
    a = p.parse_args()
    if not (a.labwc and a.grim and (a.wtype or a.hotkey)):
        p.error("labwc, grim, and either wtype or a --hotkey helper are required")
    out = a.output.resolve()
    out.mkdir(parents=True)
    for name in ("config", "runtime", "cache", "images"):
        (out / name).mkdir(mode=0o700)
    for color, rgb in [
        ("red", (255, 0, 0)),
        ("blue", (0, 0, 255)),
        ("green", (0, 255, 0)),
    ]:
        Image.new("RGB", (24, 16), rgb).save(out / (color + ".png"))
    (out / "images/a.png").write_bytes((out / "red.png").read_bytes())
    Image.new("RGB", (24, 16), (255, 255, 0)).save(out / "yellow.png")
    for directory in ("literal", "bad-only", "mixed"):
        (out / directory).mkdir()
    bad_header = b"\x89PNG\r\n\x1a\n" + bytes(64)
    (out / "bad-only/00-damaged.png").write_bytes(bad_header)
    (out / "mixed/00-damaged.png").write_bytes(bad_header)
    for relative in ("literal/frame.png[1]", "mixed/01-frame.png[1]"):
        os.link(out / "red.png", out / relative)
    (out / "sequence").mkdir()
    for alias, original in [
        ("10-A.png", "red.png"),
        ("20-B.png", "blue.png"),
        ("30-A.png", "red.png"),
    ]:
        os.link(out / original, out / "sequence" / alias)
    random_image = Image.frombytes(
        "RGB", (1100, 700), random.Random(41689).randbytes(1100 * 700 * 3)
    )
    data = BytesIO()
    random_image.save(data, format="JPEG", quality=91)
    contents = data.getvalue()
    (out / "truncated.jpg").write_bytes(contents[: len(contents) // 2])
    (out / "config/rc.xml").write_text(
        "<labwc_config><keyboard>"
        '<keybind key="F9"><action name="VirtualOutputAdd" output_name="GAYBAR-HOT"/></keybind>'
        '<keybind key="F10"><action name="VirtualOutputRemove" output_name="GAYBAR-HOT"/></keybind>'
        "</keyboard></labwc_config>\n"
    )
    env = os.environ.copy()
    for name in (
        "WAYLAND_DISPLAY",
        "WAYLAND_SOCKET",
        "DISPLAY",
        "NIRI_SOCKET",
        "LABWC_PID",
        "GAYBAR_CONTROL_SOCKET",
        "SWAYSOCK",
        "I3SOCK",
    ):
        env.pop(name, None)
    env.update(
        XDG_RUNTIME_DIR=str(out / "runtime"),
        XDG_CACHE_HOME=str(out / "cache"),
        XDG_CONFIG_HOME=str(out / "config"),
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
        LABWC_UPDATE_ACTIVATION_ENV="0",
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS="2",
        WLR_RENDERER="vulkan",
        WLR_RENDER_DRM_DEVICE=a.render_node,
    )
    file = out / "wallpaper.kdl"
    binary = a.binary.resolve()
    red = (255, 0, 0)
    blue = (0, 0, 255)
    green = (0, 255, 0)
    rules = [
        playlist("HEADLESS-1", ["red.png", "blue.png", "red.png", "green.png"]),
        playlist("*", ["blue.png", "red.png"]),
    ]
    file.write_text(kdl(*rules))

    def cli(*args, expect=True):
        cmd = subprocess.run(
            [binary, *args], env=env, text=True, capture_output=True, timeout=20
        )
        if (cmd.returncode == 0) != expect:
            raise RuntimeError(
                f"gaybar {args} exited {cmd.returncode}: {cmd.stdout}{cmd.stderr}"
            )

    def reload(text, expect=True):
        tmp = file.with_suffix(".next")
        tmp.write_text(text)
        tmp.replace(file)
        cli("reload", "--wait", expect=expect)

    def color(display):
        run = subprocess.run(
            [a.grim, "-o", display, "-"], env=env, capture_output=True, timeout=5
        )
        if run.returncode:
            return None
        with Image.open(BytesIO(run.stdout)) as image:
            return image.convert("RGB").getpixel((image.width // 3, image.height // 3))

    def expect(display, rgb, timeout=10):
        return wait(lambda: color(display) == rgb, timeout)

    def hot(op):
        cmd = (
            [a.hotkey, op]
            if a.hotkey
            else [a.wtype, "-k", "F9" if op == "add" else "F10"]
        )
        subprocess.run(cmd, env=env, check=True, timeout=5)

    checks = []
    with ExitStack() as stack:
        serverlog = stack.enter_context((out / "labwc.log").open("wb"))
        server = subprocess.Popen(
            [a.labwc, "-C", out / "config"],
            env=env,
            stdout=serverlog,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, server)
        sock = wait(
            lambda: next(
                (p for p in (out / "runtime").glob("wayland-*") if p.is_socket()), None
            )
        )
        env["WAYLAND_DISPLAY"] = sock.name
        cli("check", file)
        log_path = out / "gaybar.log"
        stream = stack.enter_context(log_path.open("wb"))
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
        expect("HEADLESS-1", red, timeout=60)
        expect("HEADLESS-2", blue, timeout=60)
        initial = child_presenters(host.pid)
        assert len(initial) == 1
        roles = set(
            re.findall(
                r'get_layer_surface\(.*?, [0-3], "([^"]+)"\)',
                log_path.read_text(errors="replace"),
            )
        )
        assert roles == {"gaybar-wallpaper"}, roles
        checks.append(
            "pure wallpaper KDL with two independent outputs and one presenter"
        )
        for expected in (blue, red):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        reload(kdl(*rules))
        cli("wallpaper", "next")
        expect("HEADLESS-1", green)
        checks.append("ordered duplicate A,B,A,C retains its second A across reload")
        # The new index 2 also names A, but it is the first occurrence, while
        # the old resident was the second. The next visible image must be D.
        for expected in (red, blue, red):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        reordered = playlist(
            "HEADLESS-1", ["blue.png", "green.png", "red.png", "red.png", "yellow.png"]
        )
        reload(kdl(reordered, rules[1]))
        cli("wallpaper", "next")
        yellow = (255, 255, 0)
        expect("HEADLESS-1", yellow)
        checks.append("reordered A,B,A,C uses the occurrence rank after B,C,A,A,D")
        # Explicitly named files and byte-ordered directory entries can
        # describe the same inode/fit, including a duplicate via a hard link.
        named = playlist("HEADLESS-1", ["red.png", "blue.png", "red.png", "yellow.png"])
        reload(kdl(named, rules[1]))
        for expected in (red, blue):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        as_dir = playlist("HEADLESS-1", ["green.png", "sequence", "yellow.png"])
        reload(kdl(as_dir, rules[1]))
        expect("HEADLESS-1", blue)
        for expected in (red, yellow):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        for expected in (green, red, blue, red):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        reload(kdl(named, rules[1]))
        cli("wallpaper", "next")
        expect("HEADLESS-1", yellow)
        checks.append(
            "named files and directory hard links retain position and duplicate rank in both directions"
        )
        def next_color(rgb):
            cli("wallpaper", "next")
            expect("HEADLESS-1", rgb)

        def select_images(*images):
            reload(kdl(playlist("HEADLESS-1", images), rules[1]))

        mutable = out / "mutable.png"
        alias = out / "alias.png"
        shutil.copyfile(out / "red.png", mutable)
        select_images("blue.png", mutable.name, "yellow.png", mutable.name, "green.png")
        next_color(red)  # Second mutable occurrence, immediately after yellow.
        before = mutable.stat()
        os.link(mutable, alias)
        after = alias.stat()
        assert (before.st_dev, before.st_ino, before.st_mtime_ns) == (
            after.st_dev, after.st_ino, after.st_mtime_ns
        )
        assert after.st_nlink == before.st_nlink + 1
        select_images("blue.png", mutable.name, "yellow.png", alias.name, "green.png")
        next_color(green)
        checks.append("a hard link created after selection retains the second occurrence")

        select_images("blue.png", mutable.name, "green.png", alias.name, "yellow.png")
        next_color(red)
        cyan = (0, 255, 255)
        Image.new("RGB", (24, 16), cyan).save(mutable)
        select_images("blue.png", mutable.name, "green.png", alias.name, "yellow.png")
        expect("HEADLESS-1", cyan)
        next_color(yellow)
        checks.append("rewriting the selected inode updates its pixels and retains its position")

        select_images("blue.png", mutable.name, "yellow.png", mutable.name, "green.png")
        next_color(cyan)
        magenta = (255, 0, 255)
        replacement = out / "replacement.png"
        Image.new("RGB", (24, 16), magenta).save(replacement)
        replacement.replace(mutable)
        assert not mutable.samefile(alias)
        select_images("blue.png", "green.png", mutable.name, mutable.name, "yellow.png")
        expect("HEADLESS-1", magenta)
        next_color(yellow)
        checks.append("an atomic path replacement retains its occurrence after reordering")

        damaged = out / "recover.png"
        shutil.copyfile(out / "truncated.jpg", damaged)
        recovering = ("blue.png", damaged.name, "yellow.png", damaged.name, "green.png")
        select_images(*recovering)
        marker = f"could not prepare {damaged}:"
        cli("wallpaper", "next")
        wait(lambda: marker in log_path.read_text())
        expect("HEADLESS-1", yellow)
        failures = log_path.read_text().count(marker)
        select_images(*recovering)
        wait(lambda: log_path.read_text().count(marker) > failures)
        expect("HEADLESS-1", yellow)
        shutil.copyfile(out / "red.png", damaged)
        select_images(*recovering)
        expect("HEADLESS-1", red)
        next_color(green)
        checks.append("a failed second occurrence retries on unchanged reload and displays repaired pixels")

        def point_link(link, target):
            new_link = link.with_suffix(".next")
            new_link.symlink_to(target)
            new_link.replace(link)

        selected_link = out / "current.png"
        point_link(selected_link, "red.png")
        select_images("green.png", selected_link.name, "yellow.png")
        point_link(selected_link, "blue.png")
        next_color(blue)
        point_link(selected_link, "red.png")
        select_images("green.png", selected_link.name, "yellow.png")
        expect("HEADLESS-1", red)
        next_color(yellow)
        checks.append("pixel reuse follows the opened generation when a selected symlink changes twice")

        cache = out / "cache/gaybar-wallpaper"
        if cache.is_dir() and any(cache.glob("*.rgba")):
            def blocked_publication():
                st = cache.stat()
                identity = f"{os.major(st.st_dev):02x}:{os.minor(st.st_dev):02x}:{st.st_ino}"
                return any("->" in line and identity in line.split()
                           for line in Path("/proc/locks").read_text().splitlines())

            def removed_layers():
                return len(re.findall(r"zwlr_layer_surface_v1[#@]\d+\.destroy\(\)",
                                      log_path.read_text()))

            for compatible in (True, False):
                suffix = "same" if compatible else "changed"
                selected = out / f"held-{suffix}.png"
                actual = out / f"decoded-{suffix}.png"
                Image.new("RGB", (24, 16), cyan).save(actual)
                point_link(selected, actual.name if compatible else "red.png")
                reload(kdl(playlist("HEADLESS-1", ["yellow.png"]), playlist("HEADLESS-2", ["blue.png"])))
                expect("HEADLESS-1", yellow)
                original = playlist("HEADLESS-1", ["yellow.png", selected.name, "green.png"])
                reload(kdl(original, playlist("HEADLESS-2", ["blue.png"])))
                expect("HEADLESS-1", yellow)
                expect("HEADLESS-2", blue)
                if not compatible:
                    point_link(selected, actual.name)
                cache_fd = os.open(cache, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    fcntl.flock(cache_fd, fcntl.LOCK_EX)
                    cli("wallpaper", "next")
                    wait(blocked_publication)
                    if not compatible:
                        point_link(selected, "red.png")
                    destroys = removed_layers()
                    changed = playlist("HEADLESS-1", ["blue.png", "yellow.png", selected.name, "green.png"])
                    reload(kdl(changed))
                    # The second output's destroy proves the new plan was consumed
                    # while the first output's decoder was waiting to publish.
                    wait(lambda: removed_layers() > destroys)
                    assert blocked_publication()
                    if compatible:
                        selected.unlink()
                finally:
                    os.close(cache_fd)
                expect("HEADLESS-1", cyan if compatible else red)
                next_color(green)
            checks.append("a reload accepts compatible in-flight pixels after unlink and rejects a changed generation")
        else:
            print("Skipped the in-flight publication check because the session has no disk cache.", flush=True)

        source_file = out / "discovery.kdl"
        for source, valid in [
            ("literal/frame.png[1]", True),
            ("literal", True),
            ("bad-only/00-damaged.png", False),
            ("bad-only", False),
            ("mixed", True),
        ]:
            source_file.write_text(kdl(playlist("HEADLESS-1", [source])))
            cli("check", "--preflight", source_file, expect=valid)
        reload(kdl(playlist("HEADLESS-1", ["literal/frame.png[1]"]), rules[1]))
        expect("HEADLESS-1", red)
        reload(kdl(playlist("HEADLESS-1", ["green.png"]), rules[1]))
        expect("HEADLESS-1", green)
        reload(kdl(playlist("HEADLESS-1", ["mixed"]), rules[1]))
        expect("HEADLESS-1", red)
        checks.append(
            "literal bracket filenames and corrupt headers behave consistently in named and directory discovery"
        )
        reload(kdl(*rules))
        for expected in (blue, red, green):
            cli("wallpaper", "next")
            expect("HEADLESS-1", expected)
        reload("schema {", expect=False)
        expect("HEADLESS-1", green)
        reload(kdl(*rules, bar="one"))
        reload(kdl(*rules, bar="two"))
        assert child_presenters(host.pid) == initial
        expect("HEADLESS-1", green)
        checks.append(
            "invalid replacement keeps pixels, bar-only edits retain presenter"
        )
        live = [
            playlist("HEADLESS-1", ["images"]),
            playlist("*", ["blue.png", "red.png"]),
        ]
        reload(kdl(*live, bar="two"))
        expect("HEADLESS-1", red)
        (out / "images/b.png").write_bytes((out / "blue.png").read_bytes())
        reload(kdl(*live, bar="two"))
        cli("wallpaper", "next")
        expect("HEADLESS-1", blue)
        checks.append("relative directory paths, existing directory rescan and switch")
        for _ in range(2):
            hot("add")
            expect("GAYBAR-HOT", blue)
            cli("wallpaper", "next")
            expect("GAYBAR-HOT", red)
            hot("remove")
            wait(lambda: color("GAYBAR-HOT") is None)
        removes = re.findall(
            r"wl_registry[#@]\d+\.global_remove\(\d+\)", log_path.read_text()
        )
        assert len(removes) >= 2
        checks.append(
            "two actual output additions, removals and remapped output colors"
        )
        reload(kdl(playlist("*", ["red.png"]), bar="two"))
        expect("HEADLESS-1", red)
        reload(kdl(playlist("*", ["truncated.jpg"]), bar="two"))
        wait(lambda: "could not prepare" in log_path.read_text())
        assert color("HEADLESS-1") == red
        # The explicit index selects the same physical GPU as the incumbent
        # while exercising process replacement on multi-device systems.
        selected = re.search(r"\[Vulkan\] Selected device (\d+):", log_path.read_text())
        assert selected
        device_index = a.alternate_device or selected.group(1)
        reload(kdl(playlist("HEADLESS-1", ["red.png"]), bar="two"))
        expect("HEADLESS-1", red)
        incumbent = child_presenters(host.pid)
        assert len(incumbent) == 1
        reload(kdl(playlist("HEADLESS-1", ["truncated.jpg"]), bar="two", device=device_index),
               expect=False)
        expect("HEADLESS-1", red)
        wait(lambda: child_presenters(host.pid) == incumbent)
        reload(kdl(playlist("HEADLESS-1", ["blue.png"]), bar="two", device=device_index))
        expect("HEADLESS-1", blue)
        wait(lambda: len(ids := child_presenters(host.pid)) == 1 and ids != incumbent)
        checks.append("a failed first frame on the sole selected output preserves the incumbent and permits retry")

        def paired(left, right, device=None):
            return kdl(playlist("HEADLESS-1", [left]), playlist("HEADLESS-2", [right]),
                       bar="two", device=device)

        reload(paired("red.png", "green.png"))
        expect("HEADLESS-1", red)
        expect("HEADLESS-2", green)
        incumbent = child_presenters(host.pid)
        assert len(incumbent) == 1
        reload(paired("blue.png", "truncated.jpg", device_index), expect=False)
        expect("HEADLESS-1", red)
        expect("HEADLESS-2", green)
        wait(lambda: child_presenters(host.pid) == incumbent)
        reload(paired("blue.png", "red.png", device_index))
        expect("HEADLESS-1", blue)
        expect("HEADLESS-2", red)
        wait(lambda: len(children := child_presenters(host.pid)) == 1 and children != incumbent)
        checks.append("two-output device replacement rejects partial images and publishes both valid frames")
        reload(kdl(bar="two"))
        wait(lambda: not child_presenters(host.pid))
        reload(kdl(playlist("*", ["red.png"]), bar="two"))
        expect("HEADLESS-1", red)
        last = child_presenters(host.pid)
        assert len(last) == 1 and last != initial
        stop(host)
        wait(lambda: all(not Path(f"/proc/{pid}").exists() for pid in last))
        checks.append(
            "remove and restore wallpaper, then cleanly retire child on shutdown"
        )
    print("\n".join(checks))
    (out / "checks.json").write_text(json.dumps(checks, indent=2) + "\n")


if __name__ == "__main__":
    main()
