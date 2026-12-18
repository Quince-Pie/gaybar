#!/usr/bin/env python3
"""Check all preview pixels and consecutive surface damage in two private Wayland sequences."""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
import numpy as np
from PIL import Image


def private_session(out, node, stack, tools):
    out.mkdir()
    for name in ("runtime", "config", "cache", "frames"):
        (out / name).mkdir(mode=0o700)
    (out / "config/rc.xml").write_text("<labwc_config/>\n")
    env = os.environ.copy()
    for name in (
        "WAYLAND_DISPLAY",
        "WAYLAND_SOCKET",
        "DISPLAY",
        "NIRI_SOCKET",
        "LABWC_PID",
        "SWAYSOCK",
        "I3SOCK",
        "GAYBAR_CONTROL_SOCKET",
    ):
        env.pop(name, None)
    env.update(
        XDG_RUNTIME_DIR=str(out / "runtime"),
        XDG_CACHE_HOME=str(out / "cache"),
        XDG_CONFIG_HOME=str(out / "config"),
        LABWC_UPDATE_ACTIVATION_ENV="0",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS="1",
        WLR_RENDERER="vulkan",
        WLR_RENDER_DRM_DEVICE=node,
    )
    log = stack.enter_context((out / "compositor.log").open("wb"))
    server = subprocess.Popen(
        [tools, "-C", out / "config"], env=env, stdout=log, stderr=subprocess.STDOUT
    )
    stack.callback(stop, server)
    end = time.monotonic() + 10
    while time.monotonic() < end:
        for path in (out / "runtime").glob("wayland-*"):
            if path.is_socket():
                return env | {
                    "WAYLAND_DISPLAY": path.name,
                    "WAYLAND_DEBUG": "client",
                    "GAYBAR_WALLPAPER_VALIDATION": "1",
                    "VK_LAYER_VALIDATE_SYNC": "1",
                    "VK_LOADER_DEBUG": "layer",
                }
        if server.poll() is not None:
            break
        time.sleep(0.04)
    raise RuntimeError(f"Compositor failed to create a socket, see {out / 'compositor.log'}")


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=4)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def kdl_quote(val: str) -> str:
    return '"' + val.replace("\\", "\\\\").replace('"', '\\"') + '"'


def write_preview_kdl(path: Path, device: str, images: list[Path], dark: bool) -> None:
    style = "regular" if dark else "clear"
    appearance = "dark" if dark else "light"
    motion = "lens" if dark else "sweep"
    tint_attr = ' tint="#29c78f80"' if dark else ""
    img_lines = "\n".join(
        f'        image {kdl_quote(str(img))} fit="fill" crop="center"' for img in images
    )
    text = (
        "schema 1\n\n"
        f"wallpaper device={kdl_quote(device)} {{\n"
        '    output "*" interval="0s" shuffle=#false gamemode=#false {\n'
        f'        transition enabled=#true duration="2.4s" style={kdl_quote(style)} '
        f"appearance={kdl_quote(appearance)} motion={kdl_quote(motion)}{tint_attr}\n"
        f"{img_lines}\n"
        "    }\n"
        "}\n"
    )
    path.write_text(text)


def capture(out: Path, binary: Path, images: list[Path], dark: bool, args) -> None:
    with ExitStack() as stack:
        env = private_session(out, args.render_node, stack, args.labwc)
        cfg = out / "preview.kdl"
        write_preview_kdl(cfg, args.device, images, dark)
        run_env = env | {
            "GAYBAR_WALLPAPER_PREVIEW_DIR": str(out / "frames"),
            "GAYBAR_CONTROL_SOCKET": str(out / "runtime/control.sock"),
        }
        log = stack.enter_context((out / "client.log").open("wb"))
        client = subprocess.Popen(
            [str(binary), "run", "-c", str(cfg)],
            env=run_env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, client)
        if client.wait(timeout=args.timeout) != 0:
            raise RuntimeError(f"Preview failed, see {out / 'client.log'}")
    trace = (out / "client.log").read_text()
    if not re.search(r'Insert instance layer "VK_LAYER_KHRONOS_validation"', trace):
        raise RuntimeError("The Vulkan loader did not report loading Khronos validation")
    if any(
        s in trace
        for s in ("[Vulkan ERROR]", "Validation Error:", "VUID-", "AddressSanitizer")
    ):
        raise RuntimeError(f"Validation error, see {out / 'client.log'}")


def check(original: Path | None, current: Path, first_image: Path, second_image: Path) -> None:
    meta = json.loads((current / "frames/frames.json").read_text())
    width, height = meta["width"], meta["height"]
    trace = (current / "client.log").read_text()
    m_surf = re.search(
        r'get_layer_surface\(.*?, (wl_surface[#@]\d+), wl_output[#@]\d+, 0, "gaybar-wallpaper"\)',
        trace,
    )
    if not m_surf:
        raise RuntimeError(f"Missing gaybar-wallpaper layer surface in {current / 'client.log'}")
    surface = m_surf[1]
    frames, pending = [], None
    for line in trace.splitlines():
        if "-> " + surface + "." not in line:
            continue
        if m := re.search(r"\.attach\(wl_buffer[#@](\d+)", line):
            assert pending is None
            pending = (int(m[1]), [])
        if m := re.search(r"\.damage_buffer\((-?\d+), (-?\d+), (\d+), (\d+)\)", line):
            assert pending is not None
            pending[1].append(tuple(map(int, m.groups())))
        if ".commit()" in line and pending is not None:
            frames.append(pending)
            pending = None
    files = sorted((current / "frames").glob("frame-*.bgra"))
    assert meta["frames"] == len(files) == 61 and len(frames) == len(files) + 1
    with Image.open(first_image) as source:
        if source.size != (width, height):
            raise ValueError("The two default patterned fixtures require a 1280x720 headless output")
        prev = np.asarray(source.convert("RGBA"))[:, :, [2, 1, 0, 3]]
    with Image.open(second_image) as dst_source:
        expected_final = np.asarray(dst_source.convert("RGBA"))[:, :, [2, 1, 0, 3]]
    results = []
    for frame, ((buffer, rects), path) in enumerate(zip(frames[1:], files, strict=True)):
        now = np.fromfile(path, np.uint8).reshape(height, width, 4)
        diff_comp = 0
        if original is not None:
            ref = np.fromfile(original / "frames" / path.name, np.uint8).reshape(height, width, 4)
            diff_comp = int((now != ref).sum())
        elif frame == 60:
            diff_comp = int((now != expected_final).sum())
        cover = np.zeros((height, width), np.bool_)
        for x, y, w, h in rects:
            assert 0 <= x < x + w <= width and 0 <= y < y + h <= height
            cover[y : y + h, x : x + w] = True
        changed = np.any(prev != now, axis=2)
        results.append(
            dict(
                frame=frame,
                buffer=buffer,
                changed=int(changed.sum()),
                announced=int(cover.sum()),
                missed=int((changed & ~cover).sum()),
                different_components=diff_comp,
            )
        )
        prev = now
    bad = [row for row in results if row["missed"] or row["different_components"]]
    report = dict(
        frames=results,
        passed=not bad,
        comparable_damage_steps=len(results) - 1,
        damage_reduction=1
        - sum(x["announced"] for x in results[1:]) / (width * height * (len(results) - 1)),
    )
    (current / "comparison.json").write_text(json.dumps(report, indent=2) + "\n")
    if bad:
        raise RuntimeError(str(bad))
    print(
        f"{current.name} passed 61 frames and every changed pixel, "
        f"announced area reduction {report['damage_reduction']:.3%}"
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--worker", "--gaybar", dest="worker", type=Path, required=True)
    p.add_argument("--original", type=Path, default=None, help="optional baseline gaybar binary")
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--device", default="discrete")
    p.add_argument("--labwc", default=shutil.which("labwc"))
    p.add_argument("--timeout", type=int, default=100)
    a = p.parse_args()
    if not a.labwc:
        p.error("labwc must be on PATH or supplied with --labwc")
    out = a.output.resolve()
    out.mkdir(parents=True)
    images = [Path(__file__).resolve().parent / "fixtures" / (k + ".png") for k in ("a", "b")]
    for dark in (False, True):
        motion = "lens" if dark else "sweep"
        original = out / ("original-" + motion) if a.original is not None else None
        current = out / ("candidate-" + motion)
        if original is not None:
            capture(original, a.original.resolve(), images, dark, a)
        capture(current, a.worker.resolve(), images, dark, a)
        check(original, current, images[0], images[1])


if __name__ == "__main__":
    main()
