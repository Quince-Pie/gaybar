"""Check live compositor blur and output-aligned wallpaper Liquid Glass in a private stock niri session."""

import argparse
import io
import json
import os
import re
import signal
import subprocess
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

from PIL import Image


def wait_for(test, message, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if value := test():
            return value
        time.sleep(0.05)
    raise TimeoutError(message)


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["native", "wallpaper"])
    parser.add_argument("--bar", required=True, type=Path)
    parser.add_argument("--niri", required=True, type=Path)
    parser.add_argument(
        "--offscreen",
        action="store_true",
        help="place the entire group beyond the output",
    )
    parser.add_argument("--inactive", action="store_true")
    parser.add_argument(
        "--popup-click",
        type=Path,
        help="use the glass-tools virtual pointer to open and verify a popup",
    )
    parser.add_argument(
        "--interaction",
        type=Path,
        help="use gaybar-glass-click to verify hover, press, release and tint reload",
    )
    parser.add_argument("--group", action="store_true")
    parser.add_argument(
        "--controls",
        action="store_true",
        help="keep a full bar and use the marked views only as interaction targets",
    )
    parser.add_argument(
        "--layout",
        action="store_true",
        help="compare scaled mixed-height view-owned materials",
    )
    parser.add_argument("--weston", default="weston")
    parser.add_argument("--grim", default="grim")
    parser.add_argument(
        "--scale",
        type=float,
        choices=(1, 1.25),
        default=1.0,
        help="output scale of the private test session",
    )
    a = parser.parse_args()
    marked = a.layout or (a.controls and a.interaction is not None)
    ui = 1.5 if marked else 1.0
    native = a.mode == "native"
    if a.popup_click and (a.group or a.layout or a.offscreen):
        parser.error("--popup-click defines a separate popup scene")
    if a.layout and (a.group or a.offscreen):
        parser.error("--layout defines its own visible group")
    if a.controls and (a.layout or a.group or not (a.interaction or a.popup_click)):
        parser.error(
            "--controls requires --interaction or --popup-click and defines its own view"
        )
    if a.interaction and (a.popup_click or a.offscreen or a.inactive):
        parser.error("--interaction needs a visible active panel without a popup")
    if a.offscreen and not a.group:
        parser.error("--offscreen requires --group")

    pane_height = round(40 * a.scale * ui)
    strip_height = round(140 * a.scale)

    with (
        tempfile.TemporaryDirectory(prefix="gaybar-glass-display-") as tmp,
        ExitStack() as stack,
    ):
        dest = Path(tmp)
        env = os.environ.copy()
        for key in ("DISPLAY", "NIRI_SOCKET", "WAYLAND_SOCKET"):
            env.pop(key, None)
        env.update(
            XDG_RUNTIME_DIR=tmp,
            XDG_CONFIG_HOME=str(dest / "config"),
            XDG_DATA_HOME=str(dest / "data"),
            XDG_CACHE_HOME=str(dest / "cache"),
            NO_AT_BRIDGE="1",
            DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(dest / "no-bus"),
        )
        for p in ("config", "data", "cache/fontconfig"):
            (dest / p).mkdir(parents=True)

        def launch(name, cmd, **extra):
            log = stack.enter_context((dest / (name + ".log")).open("wb"))
            proc = subprocess.Popen(
                cmd, env=env | extra, stdout=log, stderr=subprocess.STDOUT
            )
            stack.callback(stop, proc)
            return proc

        def picture():
            data = subprocess.check_output(
                [a.grim, "-s", str(a.scale), "-"], env=env, stderr=subprocess.DEVNULL
            )
            with Image.open(io.BytesIO(data)) as im:
                return im.convert("RGBA")

        def visible_part(im):
            return im.crop((120, 0, im.width, strip_height)).tobytes()

        def await_picture(expected):
            last = None

            def matches():
                nonlocal last
                last = visible_part(picture())
                return last == expected

            try:
                wait_for(matches, "display did not reach the expected pixels")
            except TimeoutError:
                n = sum(x != y for x, y in zip(last or b"", expected))
                raise AssertionError(
                    f"live framebuffer differs in {n} of {len(expected)} channels"
                ) from None

        def reload(socket, success=True):
            cmd = subprocess.run(
                [a.bar, "reload", "--json"],
                check=False,
                env=env | {"GAYBAR_CONTROL_SOCKET": str(socket)},
                capture_output=True,
                text=True,
                timeout=30,
            )
            if (cmd.returncode == 0) != success:
                raise RuntimeError(cmd.stdout + cmd.stderr)
            return json.loads(cmd.stdout) if success else None

        launch(
            "weston",
            [
                a.weston,
                "--backend=headless",
                "--renderer=gl",
                "--socket=parent",
                "--width=1280",
                "--height=800",
                "--no-config",
                "--idle-time=0",
                "--log=" + str(dest / "weston-server.log"),
            ],
        )
        wait_for(
            lambda: (dest / "parent").is_socket(), "Weston did not open its socket"
        )
        (dest / "niri.kdl").write_text(
            f'output "winit" {{ scale {a.scale}; }}\n'
            'prefer-no-csd\nhotkey-overlay { skip-at-startup; }\nlayout { background-color "#385779"; }\nanimations { off; }\n'
        )
        launch("niri", [a.niri, "-c", dest / "niri.kdl"], WAYLAND_DISPLAY="parent")
        sock = wait_for(
            lambda: next((p for p in dest.glob("wayland-*") if p.is_socket()), None),
            "Niri did not open its socket",
        )
        env["WAYLAND_DISPLAY"] = sock.name
        bar = a.bar.resolve()

        if native:
            under = dest / "under.kdl"

            def underlay(color, gradient="#182030"):
                stripes = "".join(
                    f'    text "" {{ style width=8 height=140 background="{tone}" }}\n'
                    for tone in (color, gradient) * 80
                )
                under.write_text(
                    'schema 1\ntheme background="#00000000"\nview main layout=row {\n'
                    + stripes
                    + "}\noutput view=main height=140 exclusive_zone=0 layer=background "
                    "edge=top color_policy=compositor-default\n"
                )

            underlay("#d24a24")
            under_sock = dest / "under.sock"
            launch("under", [bar, "run", under], GAYBAR_CONTROL_SOCKET=str(under_sock))
            wait_for(
                lambda: (
                    picture().getpixel((round(4 * a.scale), round(80 * a.scale)))[:3]
                    == (210, 74, 36)
                ),
                "underlay did not appear",
            )

        base = picture()
        w, h = base.size
        panel = dest / "panel.kdl"
        source = dest / "owned.png"
        backdrop_opt = " backdrop=compositor" if native else " backdrop=auto"
        left = round(w / a.scale) + 500 if a.offscreen else 40
        frames = ((left, 3, 130, 34), (left + 138, 3, 130, 34))
        elements = ""
        if a.group:
            rows = "; ".join("- " + " ".join(map(str, r)) for r in frames)
            elements = " { elements { " + rows + " } }"
            backdrop_opt += " spacing=40"
        if a.inactive:
            backdrop_opt += " active=#false"
        if a.interaction:
            backdrop_opt += (
                " interactive="
                + ("view" if a.controls else "#true")
                + " tint_amount=0.5"
            )

        wall_block = ""
        if not native:
            with Image.open(root / "examples/assets/glass-backdrop.png") as im:
                first_png = io.BytesIO()
                im.save(first_png, format="PNG")
                second_png = io.BytesIO()
                im.transpose(Image.Transpose.FLIP_LEFT_RIGHT).save(
                    second_png, format="PNG"
                )
            source.write_bytes(first_png.getvalue())
            wall_block = (
                'wallpaper {\n    output "*" interval="0s" {\n'
                f'        image "{source.name}" fit=fill crop=center\n'
                '        transition duration="250ms"\n'
                "    }\n}\n"
            )

        exclusive = "0" if native else "auto"
        panel.write_text(
            'schema 1\ntheme background="#00000000"\n'
            + wall_block
            + 'view main layout=row { text "Glass"; }\n'
            + f"output view=main height=40 exclusive_zone={exclusive} layer=top edge=top color_policy=compositor-default {{\n"
            + "    glass style=regular appearance=light radius=20"
            + backdrop_opt
            + elements
            + "\n}\n"
        )
        if marked:
            geometry = "" if a.controls else " elements=view spacing=40"
            panel.write_text(
                'schema 1\ntheme background="#00000000"\n'
                + wall_block
                + "view main layout=row {\n"
                "    style align=center gap=8 { padding 0 40 }\n"
                '    text "" { style width=130 height=34 glass=capsule }\n'
                '    text "" { style width=130 height=20 border_radius=5 glass=rounded }\n'
                '    text "" { style width=90 height=30 }\n'
                f"}}\noutput view=main height=40 ui_scale=1.5 exclusive_zone={exclusive} layer=top edge=top color_policy=compositor-default {{\n"
                "    glass style=regular appearance=light"
                + geometry
                + backdrop_opt
                + "\n}\n"
            )

        panel_sock = dest / "panel.sock"

        log = dest / "panel.log"

        def promoted(trace):
            # The first frame may use live blur while the wallpaper decodes.
            # Its own effect must be gone once both buffers are attached.
            buffers = set(re.findall(r"wl_surface[#@](\d+)\.attach\(wl_buffer", trace))
            effects = set()
            for obj, event in re.findall(
                r"ext_background_effect_surface_v1[#@](\d+)\.(set_blur_region|destroy)\(",
                trace,
            ):
                if event == "destroy":
                    effects.discard(obj)
                else:
                    effects.add(obj)
            return len(buffers) >= 2 and not effects

        if a.interaction:
            proc = launch(
                "panel",
                [bar, "run", panel],
                GAYBAR_CONTROL_SOCKET=str(panel_sock),
                WAYLAND_DEBUG="client",
            )
            wait_for(lambda: panel_sock.is_socket(), "no panel control socket")
            scale = ui * a.scale
            left_x, right_x, y = (round(v * scale) for v in (100, 240, 20))

            def samples(image=None):
                if image is None:
                    image = picture()
                return tuple(
                    image.crop((x - 8, y - 3, x + 8, y + 3)).tobytes()
                    for x in (left_x, right_x)
                )

            # The wallpaper and its refracting panel commit independently.
            # Check for both buffers and a stable, painted sample before
            # attributing the next change to pointer input.
            previous = initial = samples(base)

            def resting():
                nonlocal previous
                trace = log.read_text()
                if native:
                    if ".set_blur_region(" not in trace:
                        return None
                elif not promoted(trace):
                    return None
                current = samples()
                stable = current != initial and current == previous
                previous = current
                return current if stable else None

            rest = wait_for(resting, "glass did not reach a stable resting frame")
            unmarked = round(350 * scale)

            def passive_pixels():
                return picture().crop((round(315 * scale), 0, w, pane_height)).tobytes()

            if a.controls:
                blur_count = log.read_text().count(".set_blur_region(")
            pointer = stack.enter_context(
                subprocess.Popen(
                    [
                        a.interaction,
                        sock,
                        str(left_x),
                        str(y),
                        str(w),
                        str(h),
                        "--track",
                    ],
                    stdin=subprocess.PIPE,
                    text=True,
                    env=env,
                )
            )
            stack.callback(stop, pointer)

            def move(x, y, down=False):
                assert pointer.stdin is not None
                print(x, y, int(down), file=pointer.stdin, flush=True)

            def hovering():
                a1, b1 = samples()
                return (a1, b1) if a1 != rest[0] else None

            hover = wait_for(hovering, "pointer enter did not update glass")
            if marked or a.group:
                assert hover[1] == rest[1], "hover spilled into the neighboring capsule"
            if a.controls:
                # Compare like phases. A stationary glass bar switches
                # its end caps to the cached SDF after four frames older
                # than 334 ms, even when pointer input is disabled.
                time.sleep(0.35)
                for _ in range(2):
                    move(unmarked, y)
                    wait_for(lambda: samples() == rest, "unmarked view received hover")
                    move(left_x, y)
                    wait_for(lambda: samples() == hover, "marked view lost hover")
                move(unmarked, y)
                wait_for(lambda: samples() == rest, "unmarked view retained hover")
                passive = passive_pixels()
                move(left_x, y)
                wait_for(lambda: samples() == hover, "hover did not return after rest")
                assert passive_pixels() == passive
            move(left_x, y, True)
            wait_for(lambda: samples()[0] != hover[0], "no press response")
            if a.controls:
                time.sleep(0.25)
                assert samples()[1] == rest[1] and passive_pixels() == passive
                assert log.read_text().count(".set_blur_region(") == blur_count
            move(left_x, y)
            wait_for(lambda: samples() == hover, "release did not settle back to hover")
            if marked or a.group:
                move(right_x, y)
                wait_for(
                    lambda: (v := samples())[0] == rest[0] and v[1] != rest[1],
                    "pointer motion did not transfer between elements",
                )
                move(round(174 * scale), y)
                wait_for(
                    lambda: samples() == rest, "the bridge retained an element's hover"
                )
            if a.controls:
                move(unmarked, y, True)
                time.sleep(0.25)
                assert samples() == rest and passive_pixels() == passive
                move(unmarked, y)
                assert log.read_text().count(".set_blur_region(") == blur_count
            move(left_x, y)
            wait_for(lambda: samples() == hover, "hover did not return")
            move(left_x, strip_height + 5)
            wait_for(
                lambda: samples() == rest, "pointer leave retained the last highlight"
            )
            panel.write_text(
                panel.read_text().replace("tint_amount=0.5", "tint_amount=1")
            )
            reload(panel_sock)
            wait_for(
                lambda: samples() != rest, "tint reload did not update the resting face"
            )
            assert pointer.poll() is None and proc.poll() is None
            print("Glass hover, click, release, leave and tint reload passed.")
            return

        def red_band(im, x0, x1, y):
            return [im.getpixel((x, y))[0] for x in range(x0, x1)]

        def native_pixels(before, x0, x1, y):
            original = red_band(before, x0, x1, y)
            assert max(original) - min(original) >= 100

            def blurred():
                im = picture()
                colors = red_band(im, x0, x1, y)
                return (
                    im
                    if max(colors) - min(colors) <= 15
                    and min(colors) > min(original) + 60
                    else None
                )

            return wait_for(
                blurred, "expected a light translucent face and lower stripe contrast"
            )

        if a.popup_click:
            trigger = " glass=capsule" if a.controls else ""
            interaction = "interactive=view" if a.controls else "elements=view"
            panel.write_text(
                'schema 1\ntheme background="#00000000" foreground="#000000"\n'
                + wall_block
                + "view material layout=row {\n"
                "    style glass=rounded border_radius=9\n"
                '    text ""\n}\n'
                "view main layout=row {\n"
                '    text "Open" cursor=pointer {\n'
                f'        style width="100%" height=40 text_align=center{trigger}\n'
                "        actions { primary-press popup=material anchor=bottom gravity=bottom grab=#true { size 160 48; }; }\n"
                "    }\n}\n"
                f"output view=main height=40 exclusive_zone={exclusive} edge=top color_policy=compositor-default {{\n"
                f"    glass style=regular appearance=light {interaction}"
                + backdrop_opt
                + "\n}\n"
            )
            panel_proc = launch(
                "panel",
                [bar, "run", panel],
                GAYBAR_CONTROL_SOCKET=str(panel_sock),
                WAYLAND_DEBUG="client",
            )
            if not native:
                wait_for(
                    lambda: promoted(log.read_text()), "wallpaper was not promoted"
                )
            before = wait_for(
                lambda: (
                    im if visible_part(im := picture()) != visible_part(base) else None
                ),
                "popup trigger did not paint",
            )
            blurs = log.read_text().count(".set_blur_region(")
            subprocess.run(
                [
                    a.popup_click,
                    sock,
                    str(w // 2),
                    str(pane_height // 2),
                    str(w),
                    str(h),
                ],
                env=env,
                check=True,
            )
            configure = wait_for(
                lambda: re.search(
                    r"xdg_popup[#@]\d+\.configure\((-?\d+), (-?\d+), (\d+), (\d+)\)",
                    (dest / "panel.log").read_text(),
                ),
                "popup did not configure",
            )
            x, y, pw, ph = (round(int(v) * a.scale) for v in configure.groups())
            wait_for(
                lambda: log.read_text().count(".set_blur_region(") > blurs,
                "popup did not commit compositor blur region",
            )
            if native:
                after = native_pixels(before, x + pw // 4, x + 3 * pw // 4, y + ph // 2)
                for point in ((x, y), (x + pw - 1, y), (x - 2, y + ph // 2)):
                    assert after.getpixel(point) == before.getpixel(point)
            assert panel_proc.poll() is None
            print(f"Popup committed rounded {pw} × {ph} compositor blur face.")
            return

        if native:
            proc = launch(
                "panel",
                [bar, "run", panel],
                GAYBAR_CONTROL_SOCKET=str(panel_sock),
                WAYLAND_DEBUG="client",
            )
            wait_for(
                lambda: ".set_blur_region(" in (dest / "panel.log").read_text(),
                "missing blur region",
            )
            if a.offscreen:
                await_picture(visible_part(base))
                return
            unit = ui * a.scale
            stripe = (round(75 * unit), round(140 * unit), round(20 * unit))
            face = native_pixels(base, *stripe)
            if a.layout or a.group:
                for x, y in ((40, 3), (310, 20)):
                    p = (round(x * unit), round(y * unit))
                    assert face.getpixel(p) == base.getpixel(p)
            changes = (dest / "panel.log").read_text().count(".set_blur_region(")
            underlay("#418b73", "#d7612a")
            assert reload(under_sock)["redraw"] is True
            wait_for(
                lambda: (
                    picture().getpixel((round(4 * a.scale), round(80 * a.scale)))[:3]
                    == (65, 139, 115)
                ),
                "underlay did not change",
            )
            old_band = red_band(face, *stripe)
            face = wait_for(
                lambda: im if red_band(im := picture(), *stripe) != old_band else None,
                "idle face did not follow underlay change",
            )
            band = red_band(face, *stripe)
            assert max(band) - min(band) <= 15
            assert (dest / "panel.log").read_text().count(
                ".set_blur_region("
            ) == changes
            painted = visible_part(face)
            text = panel.read_text()
            panel.write_text(
                text.replace("backdrop=compositor", 'backdrop="missing.png"')
            )
            reload(panel_sock, success=False)
            await_picture(painted)
            stop(proc)
            print("Native compositor blur and analytic SDF face passed.")
            return

        panel_proc = launch(
            "panel",
            [bar, "run", panel],
            GAYBAR_CONTROL_SOCKET=str(panel_sock),
            WAYLAND_DEBUG="client",
        )

        previous = None

        def wallpaper_pixels(reference):
            nonlocal previous
            # Check actual output, including the face when it is on screen.
            # A provider-free wallpaper reload can leave the dashboard
            # unchanged while publishing a new snapshot for the bar.
            image = picture()
            stripe = round(20 * ui * a.scale)
            span = tuple(
                red_band(
                    image, round(80 * ui * a.scale), round(140 * ui * a.scale), stripe
                )
            )
            current = visible_part(image), span
            changed = current[0] != reference[0] and (
                a.offscreen or span != reference[1]
            )
            # A moving wallpaper can change the stripe even before the
            # incoming image is the bar's new refraction source.
            settled = previous == current and time.monotonic() >= earliest
            previous = current
            return current if changed and settled else None

        wait_for(
            lambda: promoted(log.read_text()),
            "wallpaper promotion retained compositor blur",
        )
        earliest = time.monotonic()
        first = wait_for(
            lambda: wallpaper_pixels((visible_part(base), ())),
            "wallpaper-backed glass bar did not render",
        )
        source.write_bytes(second_png.getvalue())
        assert reload(panel_sock)["ok"]
        earliest = time.monotonic() + 0.25
        rotated_bytes, _ = wait_for(
            lambda: wallpaper_pixels(first),
            "bar glass did not update after wallpaper rotation",
        )
        assert promoted(log.read_text()), "wallpaper rotation retained compositor blur"
        source.write_bytes(b"corrupt")
        reload(panel_sock, success=False)
        await_picture(rotated_bytes)
        assert panel_proc.poll() is None
        panel_proc.send_signal(signal.SIGTERM)
        panel_proc.wait(5)
        print(
            "Output-aligned wallpaper Liquid Glass refraction and reload checks passed."
        )


if __name__ == "__main__":
    main()
