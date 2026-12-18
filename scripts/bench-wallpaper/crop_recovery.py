#!/usr/bin/env python3
"""Verify that corruption outside a fixed crop preserves the incumbent at the actual wallpaper surface."""

import argparse
from contextlib import ExitStack
from io import BytesIO
import json
from pathlib import Path
import random
import re
import shutil
import socket
import subprocess
from PIL import Image
from visual import private_session, stage, stop
from source_quality import material_plan
from session import wait


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--worker", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--size", required=True)
    p.add_argument("--set-mode", required=True)
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--grim", default=shutil.which("grim"))
    a = p.parse_args()
    root = a.output.resolve()
    w, h = map(int, a.size.split("x"))
    green = (17, 193, 42)
    blue = (44, 72, 219)
    with ExitStack() as stack:
        env = private_session(root, a.render_node, stack, a.labwc)
        quiet = env.copy()
        quiet.pop("WAYLAND_DEBUG", None)
        subprocess.run(
            [a.set_mode, str(w), str(h), "1"],
            env=quiet,
            check=True,
            capture_output=True,
        )
        encoded = BytesIO()
        Image.frombytes(
            "RGB", (1771, 3072), random.Random(14991).randbytes(1771 * 3072 * 3)
        ).save(encoded, format="JPEG", quality=86)
        damaged = root / "damaged-tail.jpg"
        raw = encoded.getvalue()
        damaged.write_bytes(raw[: len(raw) * 94 // 100])
        for name, rgb in [("before", green), ("after", blue)]:
            Image.new("RGB", (25, 19), rgb).save(root / f"{name}.png")
        control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stack.enter_context(control)
        stack.enter_context(child)
        log = root / "client.log"
        writer = stack.enter_context(log.open("wb"))
        found_attach = re.compile(r"wl_surface[#@][0-9]+\.attach\(wl_buffer")
        proc = subprocess.Popen(
            [a.worker, "--serve"],
            env=env,
            stdin=child,
            stdout=writer,
            stderr=subprocess.STDOUT,
        )
        child.close()
        stack.callback(stop, proc)

        def attach_count():
            return len(found_attach.findall(log.read_text()))

        def pixel():
            output = subprocess.run(
                [a.grim, "-g", "4,4 2x2", "-"],
                env=quiet,
                check=True,
                capture_output=True,
                timeout=10,
            )
            with Image.open(BytesIO(output.stdout)) as frame:
                return frame.convert("RGB").getpixel((0, 0))

        stage(control, material_plan(root / "before.png", 2, 0, "discrete"), root)
        wait(lambda: attach_count() > 0, 30)
        wait(lambda: pixel() == green, 15)
        initial = attach_count()
        results = {}
        for name, which in [("low", 3), ("center", 0), ("high", 4)]:
            previous = log.read_text().count("[wallpaper] could not prepare")
            stage(control, material_plan(damaged, 0, which, "discrete"), root)
            wait(
                lambda: (
                    log.read_text().count("[wallpaper] could not prepare") > previous
                ),
                30,
            )
            assert attach_count() == initial and pixel() == green, (
                name,
                attach_count(),
                pixel(),
            )
            assert len(list((root / "cache/gaybar-wallpaper").glob("*.rgba"))) == 1
            results[name] = dict(
                rejected=True, extra_frames=attach_count() - initial, visible=green
            )
        stage(control, material_plan(root / "after.png", 0, 0, "discrete"), root)
        wait(lambda: attach_count() > initial, 30)
        wait(lambda: pixel() == blue, 15)
        control.close()
        assert proc.wait(timeout=10) == 0
        assert not re.search(
            r"\[Vulkan ERROR\]|Validation Error:|SYNC-HAZARD", log.read_text()
        )
        results["recovered"] = blue
    (root / "summary.json").write_text(json.dumps(results, indent=2) + "\n")
    print(
        f"{w}x{h}: each damaged fixed crop rejected, incumbent pixels retained, subsequent healthy source committed"
    )


if __name__ == "__main__":
    main()
