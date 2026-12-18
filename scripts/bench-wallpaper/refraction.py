#!/usr/bin/env python3
"""Check both glass layers during real, forward and returning wallpaper switches."""

import argparse
import subprocess
import time
from contextlib import ExitStack
from io import BytesIO
from pathlib import Path

from PIL import Image
from visual import private_session, stop


def check(binary: Path, out: Path, node: str, renderer: str, motion: str) -> None:
    with ExitStack() as stack:
        env = private_session(out, node, stack, "labwc")
        env.pop("VK_LOADER_DEBUG", None)
        env.pop("WAYLAND_DEBUG", None)
        env["GAYBAR_CONTROL_SOCKET"] = str(out / "control.sock")
        Image.new("RGB", (32, 32), "#e02530").save(out / "a.png")
        Image.new("RGB", (32, 32), "#2055df").save(out / "b.png")
        config = out / "config.kdl"
        config.write_text(
            f"""schema 1
runtime renderer={renderer}
theme background="#00000000"
wallpaper {{
    output "*" interval="0s" shuffle=#false {{
        image "a.png"
        image "b.png"
        transition enabled=#true style=clear appearance=light motion={motion} duration="2.4s"
    }}
}}
view main layout=row {{ text "Glass"; }}
output view=main height=36 exclusive_zone=height edge=top color_policy=compositor-default {{
    glass style=regular appearance=dark radius=15 tint_amount=0.4 interactive=view
}}
""",
            encoding="utf-8",
        )
        trace = out / "client.log"
        log = stack.enter_context(trace.open("wb"))
        proc = subprocess.Popen(
            [binary, "run", config],
            env=env | {"WAYLAND_DEBUG": "client"},
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, proc)

        def pixels() -> list[tuple[tuple[int, ...], tuple[int, ...]]]:
            if proc.poll() is not None:
                raise RuntimeError(f"Gaybar exited, see {trace}")
            data = subprocess.check_output(
                ["grim", "-t", "ppm", "-"], env=env, timeout=5
            )
            with Image.open(BytesIO(data)) as im:
                return [
                    (im.getpixel((x, 18)), im.getpixel((x, 40)))
                    for x in range(96, im.width - 64, 24)
                ]

        def wait_for_color(color: tuple[int, ...]) -> tuple[int, ...]:
            end = time.monotonic() + 12
            while time.monotonic() < end:
                samples = pixels()
                bar, wall = samples[0]
                if (
                    wall == color
                    and bar != wall
                    and all(pair == (bar, wall) for pair in samples)
                ):
                    return bar
                time.sleep(0.02)
            raise TimeoutError(f"Missing settled glass over {color}, see {trace}")

        red = (224, 37, 48)
        blue = (32, 85, 223)
        resting = wait_for_color(red)
        for old, new in [(red, blue), (blue, red)]:
            subprocess.run(
                [binary, "wallpaper", "next"],
                env=env,
                check=True,
                timeout=10,
                stdout=subprocess.DEVNULL,
            )
            # Sample far from the text, rim and moving boundary. The uncovered
            # side must stay at rest while the covered side refracts the
            # brightened, still-glassy image. A global fade, an early switch,
            # plain transparency and simply switching the source pixels fail.
            split = 0
            active = set()
            end = time.monotonic() + 12
            while time.monotonic() < end:
                samples = pixels()
                if all(wall == new for _, wall in samples):
                    break
                covered = [
                    bar
                    for bar, wall in samples
                    if wall != new
                    and bar != wall
                    and (
                        (wall[2] > 245 and bar[2] > 245 and bar[1] > 115)
                        if new == blue
                        else (wall[0] > 245 and bar[0] > 245 and bar[1] > 55)
                    )
                ]
                if (resting, old) in samples and len(covered) >= 3:
                    split += 1
                    active.update(covered)
            if not split:
                raise AssertionError(
                    f"{motion} did not cross the bar over {old}, see {trace}"
                )
            resting = wait_for_color(new)
            if not active - {resting}:
                raise AssertionError("The active lens showed only the endpoint")
            print(f"{motion} over {old} passed with {split} split frames")
        text = trace.read_text(encoding="utf-8")
        if any(s in text for s in ("frame failed", "VUID-", "[Vulkan ERROR]")):
            raise AssertionError(f"Frame or validation failure, see {trace}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--render-node", default="/dev/dri/renderD128")
    parser.add_argument(
        "--renderer",
        choices=["skia-software-sdr", "skia-graphite-vulkan", "auto"],
        default="auto",
    )
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True)
    for motion in ("sweep", "lens"):
        check(
            args.binary.resolve(),
            root / motion,
            args.render_node,
            args.renderer,
            motion,
        )


if __name__ == "__main__":
    main()
