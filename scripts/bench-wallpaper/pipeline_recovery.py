#!/usr/bin/env python3
"""Control real compiler completion across a KDL reload and verify presented pixels."""

from contextlib import ExitStack
from io import BytesIO
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
from PIL import Image
from session import child_presenters, kdl, playlist, wait
from visual import private_session, stop


def scenario(path, a, case):
    remove = case == "remove"
    shader = "capture8Fragment" if case == "common" else "regularFragment"
    with ExitStack() as stack:
        env = private_session(path, a.render_node, stack, a.labwc)
        env.pop("GAYBAR_CONTROL_SOCKET", None)
        env.pop("WAYLAND_DEBUG", None)
        for s, c in [
            ("red", "red"),
            ("blue", "blue"),
            ("lime", "lime"),
            ("yellow", "yellow"),
            ("magenta", "magenta"),
            ("cyan", "cyan"),
        ]:
            Image.new("RGB", (80, 53), c).save(path / (s + ".png"))
        conf = path / "wallpaper.kdl"
        clear = lambda *s, name="*": (
            kdl(playlist(name, [x + ".png" for x in s], True))
            .replace("style=regular", "style=clear")
            .replace("1100ms", "120ms")
        )
        conf.write_text(kdl(playlist("*", ["red.png", "blue.png"], True)))
        os.mkfifo(path / "gate", 0o600)
        gate = os.open(path / "gate", os.O_RDWR | os.O_CLOEXEC)
        stack.callback(os.close, gate)
        regular = env | {
            "GAYBAR_COMPILE_TEST_DIR": str(path),
            "GAYBAR_COMPILE_TEST_SHADER": shader,
            "LD_PRELOAD": str(a.fault.resolve()),
        }
        log = stack.enter_context((path / "session.log").open("wb"))
        proc = subprocess.Popen(
            [a.binary, "run", conf], env=regular, stdout=log, stderr=subprocess.STDOUT
        )
        stack.callback(stop, proc)

        def release():
            try:
                os.write(gate, b"F")
            except OSError:
                pass

        stack.callback(release)
        wait(lambda: (path / "holding").exists(), timeout=15)

        def color():
            buf = subprocess.run(
                [a.grim, "-o", "HEADLESS-1", "-"],
                env=env,
                capture_output=True,
                check=True,
                timeout=5,
            )
            with Image.open(BytesIO(buf.stdout)) as im:
                return im.getpixel((im.width // 2, im.height // 2))[:3]

        def expect(rgb, timeout=12):
            wait(lambda: color() == rgb, timeout=timeout)

        expect((255, 0, 0))
        (orig,) = child_presenters(proc.pid)

        def cmd(*args):
            subprocess.run(
                [a.binary, *args], env=env, check=True, capture_output=True, timeout=8
            )

        if remove:
            conf.write_text(clear("lime", "yellow", name="NOT-ON-THIS-COMPOSITOR"))
            cmd("reload", "--wait")
            wait(lambda: color() != (255, 0, 0))
        else:
            cmd("wallpaper", "next")
            # Wait until the replacement source is decoded, then hold the shader
            # call across the config commit while the output still owns A.
            wait(lambda: len(list((path / "cache").rglob("*.rgba"))) >= 2)
            expect((255, 0, 0))
        conf.write_text(clear("lime", "yellow"))
        cmd("reload", "--wait")
        os.write(gate, b"F")
        expect((0, 255, 0))
        cmd("wallpaper", "next")
        expect((255, 255, 0))
        conf.write_text(
            kdl(playlist("*", ["magenta.png", "cyan.png"], True)).replace(
                "1100ms", "120ms"
            )
        )
        cmd("reload", "--wait")
        expect((255, 0, 255))
        cmd("wallpaper", "next")
        expect((0, 255, 255))
        assert child_presenters(proc.pid) == [orig]
        stop(proc)
        log.flush()
        text = (path / "session.log").read_text()
        assert "Validation Error" not in text and "VUID-" not in text, text
        return {
            "selection_removed": remove,
            "failed_program": shader,
            "recovered_regular_frames": ["magenta", "cyan"],
            "stalled_scene_retained": True,
            "later_clear_frames": ["lime", "yellow"],
            "presenter_pid": orig,
        }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--fault", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--grim", default=shutil.which("grim"))
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument(
        "--cases",
        nargs="+",
        choices=("same", "remove", "common"),
        default=("same", "remove", "common"),
    )
    a = p.parse_args()
    a.binary = a.binary.resolve(strict=True)
    root = a.output.resolve()
    root.mkdir()
    checks = [scenario(root / name, a, name) for name in a.cases]
    (root / "summary.json").write_text(json.dumps(checks, indent=2))
    print(json.dumps(checks))


if __name__ == "__main__":
    main()
