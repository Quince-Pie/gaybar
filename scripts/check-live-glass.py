"""Exercise live popup refraction on a private Weston and nested niri display."""

import argparse
import io
import json
import math
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

import numpy as np
from PIL import Image


def wait(test, message, timeout=15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = test()
        if result is not None and result is not False:
            return result
        time.sleep(0.025)
    raise AssertionError(message)


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def assert_running(proc):
    if proc.poll() is not None:
        raise AssertionError(f"{proc.args[0]} exited with {proc.returncode}")


def pattern(x, y, w, h, phase):
    v, u = np.ogrid[y : y + h, x : x + w]
    u, v = u + 53 * phase, v + 17 * phase
    a = np.empty((h, w, 3), np.uint8)
    a[:, :, 0], a[:, :, 1], a[:, :, 2] = (
        (3 * u + v) % 256,
        (11 * v + u // 2) % 256,
        (u // 12 % 2) * 255,
    )
    return a


def niri_config(scale):
    return f"""output "winit" {{ scale {scale}; }}
prefer-no-csd
cursor {{ hide-after-inactive-ms 1; }}
hotkey-overlay {{ skip-at-startup; }}
animations {{ off; }}
layout {{
    background-color "#385779"
    gaps 0
    default-column-width {{ proportion 1.0; }}
    border {{ off; }}
    focus-ring {{ off; }}
    shadow {{ off; }}
}}
"""


# A regular terminal repaints staggered bands. Space pauses and resumes
# the moving window, so a viewer can inspect a refracted edge at rest.
DEMO_WINDOW = r"""
import math, os, select, sys, time, tty
tty.setcbreak(0)
print("\033[?25l", end="")
colors=((21,37,74),(49,96,199),(104,199,219),(240,237,212),(249,149,90),(143,46,74),(68,44,111))
phase=0.
paused=False
while True:
    cols,rows=os.get_terminal_size()
    frame=["\033[H"]
    for j in range(rows):
        shift=int(phase + 3*math.sin(0.3*j+phase/16)) + j//3
        for i in range(-(shift%12),cols,12):
            rgb=colors[((i+shift)//12)%len(colors)]
            k=0.94 if j%6 else 1
            tone=";".join(str(int(c*k)) for c in rgb)
            frame.append(f"\033[48;2;{tone}m"+" "*(min(i+12,cols)-max(i,0)))
        if j+1!=rows: frame.append("\r\n")
    frame.append(f"\033[{max(1,rows-2)};3H\033[48;2;22;28;47m\033[97m  Foot    Space to {'resume' if paused else 'pause'}    Q to quit  \033[0m")
    sys.stdout.write("".join(frame))
    if select.select([0],[],[],0.065)[0]:
        c=os.read(0,1)
        if c in (b'q',b'Q',b''): break
        if c==b' ': paused=not paused
    if not paused: phase+=0.8
"""


class Display:
    def __init__(self, args, stack, root, scale):
        self.args, self.stack, self.root, self.scale = args, stack, root, scale
        self.results = []
        env = self.env = os.environ.copy()
        for var in (
            "WAYLAND_SOCKET",
            "NIRI_SOCKET",
            "DISPLAY",
            "WAYLAND_DISPLAY",
            "GAYBAR_CONTROL_SOCKET",
        ):
            env.pop(var, None)
        env.update(
            XDG_RUNTIME_DIR=str(root),
            XDG_CONFIG_HOME=str(root / "config"),
            XDG_CACHE_HOME=str(root / "cache"),
            XDG_DATA_HOME=str(root / "data"),
            NO_AT_BRIDGE="1",
            DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "no-bus"),
        )
        for p in ("config", "data", "cache/fontconfig"):
            (root / p).mkdir(parents=True)
        if args.demo:
            self.demo()
            return
        self.launch(
            "weston",
            [
                args.weston,
                "--backend=headless",
                "--renderer=gl",
                "--socket=parent",
                "--width=1280",
                "--height=800",
                "--idle-time=0",
                "--no-config",
                "--log=" + str(root / "weston-server.log"),
            ],
        )
        wait(lambda: (root / "parent").is_socket(), "headless Weston did not start")
        self.outer = self.compositor("outer", args.outer, 1, "parent")
        self.socket = self.compositor("inner", args.niri, scale, self.outer.name)
        env["WAYLAND_DISPLAY"] = self.socket.name
        self.ipc = wait(
            lambda: next(self.root.glob(f"niri.{self.socket.name}.*.sock"), None),
            "missing private IPC socket",
        )
        self.shots = 0
        self.w, self.h = self.picture().size
        # Submit the native projection of this maximized app's logical
        # size. Its last column may lie just beyond the screen.
        units = round(120 * scale)

        def buffer_pixels(extent):
            logical = (extent * 120 + units // 2) // units
            return (logical * units + 60) // 120

        self.bw, self.bh = map(buffer_pixels, (self.w, self.h))
        if args.resampled:
            # A deliberately resampled source exercises the 10-bit path
            # on targets where the viewport projects to a different size.
            self.bw += 1
        self.window = self.launch(
            "window", [args.window, self.socket, str(self.bw), str(self.bh)], pipe=True
        )
        self.paint(0)
        # A maximized toplevel has integer logical dimensions. Its
        # presentation can be one pixel wider or narrower than the screen.
        # Record the actual projected image, including any edge columns.
        pattern_zero = pattern(0, 0, self.w, self.h, 0).astype(np.int16)

        def projected():
            im = np.asarray(self.picture())
            return im if np.abs(im - pattern_zero).mean() < 12 else None

        self.initial = wait(projected, "window did not reach the output")
        print(f"Window mapped at {self.w} × {self.h} on scale {scale:g}", flush=True)
        self.pointer = self.launch(
            "pointer",
            [args.click, self.socket, "4", "4", str(self.w), str(self.h), "--track"],
            pipe=True,
        )

    def launch(self, name, cmd, pipe=False, **extra):
        log = self.stack.enter_context((self.root / (name + ".log")).open("wb"))
        proc = self.stack.enter_context(
            subprocess.Popen(
                cmd,
                env=self.env | extra,
                stdin=subprocess.PIPE if pipe else subprocess.DEVNULL,
                stdout=subprocess.PIPE if pipe else log,
                stderr=log,
                bufsize=0,
            )
        )
        self.stack.callback(stop, proc)
        return proc

    def demo(self):
        # The parent is used only for the outer winit window. All other
        # clients get the new socket in our private runtime directory.
        display = os.environ.get("WAYLAND_DISPLAY")
        if not display:
            raise SystemExit("--demo needs an existing Wayland display")
        parent = Path(display)
        if not parent.is_absolute():
            parent = Path(os.environ["XDG_RUNTIME_DIR"]) / parent
        if not parent.is_socket():
            raise SystemExit(f"Wayland parent socket missing at {parent}")
        self.socket = self.compositor("demo", self.args.niri, self.scale, str(parent))
        self.env["WAYLAND_DISPLAY"] = self.socket.name
        terminal = self.launch(
            "sample",
            [
                self.args.foot,
                "-m",
                "-c",
                "/dev/null",
                "-T",
                "Glass sample",
                sys.executable,
                "-u",
                "-c",
                DEMO_WINDOW,
            ],
        )
        bar = self.launch(
            "bar",
            [self.args.bar, "run", self.args.sample],
            GAYBAR_CONTROL_SOCKET=str(self.root / "preview.sock"),
        )
        print(
            "Click CPU in the nested bar. Click outside to dismiss. Close the nested window to finish.",
            flush=True,
        )
        while self.demo_process.poll() is None:
            if terminal.poll() is not None or bar.poll() is not None:
                # Closing the parent window disconnects both clients.
                if self.demo_process.poll() is not None:
                    break
                if terminal.returncode or bar.returncode:
                    for name in ("sample", "bar"):
                        print(
                            (self.root / f"{name}.log").read_text()[-1600:],
                            file=sys.stderr,
                        )
                    raise SystemExit("The preview client stopped.")
                break
            time.sleep(0.15)

    def compositor(self, name, exe, scale, parent):
        config = self.root / (name + ".kdl")
        text = niri_config(scale)
        if name == "inner":
            text += 'window-rule { match app-id="^gaybar-glass-test-window$"; block-out-from "screen-capture"; }\n'
            text += f"""window-rule {{
                match app-id="^glass-sample-terminal$"
                open-floating true
                default-column-width {{ fixed 300; }}
                default-window-height {{ fixed 260; }}
                default-floating-position x={round(640 / scale)} y=52 relative-to="top-left"
            }}
"""
        config.write_text(text)
        old = set(self.root.glob("wayland-*"))
        limits = {}
        if name == "inner" and self.args.pressure:
            limits["NIRI_GLASS_CLIENT_MIB"] = "1"
        proc = self.launch(
            name,
            [exe, "-c", config],
            **limits,
            WAYLAND_DISPLAY=parent,
            RUST_LOG="niri=info,smithay=info",
            RUST_BACKTRACE="1",
        )

        if name == "demo":
            self.demo_process = proc

        def started():
            assert_running(proc)
            return next(
                (
                    p
                    for p in self.root.glob("wayland-*")
                    if p.is_socket() and p not in old
                ),
                None,
            )

        return wait(started, f"{name} did not publish a new Wayland socket")

    def picture(self, direct=False):
        # Read the *presented* winit output through its parent. Capturing
        # inside the compositor under test could mask stale output damage.
        if direct:
            # Native dimensions matter when fractional output extents
            # round to whole logical pixels. This IPC socket belongs only
            # to the inner compositor in the new private runtime directory.
            assert self.ipc.parent == self.root and self.ipc.is_socket()
            self.shots += 1
            shot = self.root / f"inner-{self.shots}.png"
            subprocess.run(
                [
                    self.args.niri,
                    "msg",
                    "action",
                    "screenshot-screen",
                    "--show-pointer",
                    "false",
                    "--path",
                    shot,
                ],
                env=self.env | {"NIRI_SOCKET": str(self.ipc)},
                check=True,
                timeout=8,
            )

            def read():
                try:
                    with Image.open(shot) as im:
                        return im.convert("RGB")
                except OSError:
                    return None

            return wait(read, "missing private screen capture", 4)
        assert self.outer.parent == self.root and self.outer.is_socket()
        env = self.env | {"WAYLAND_DISPLAY": self.outer.name}
        data = subprocess.check_output(
            [self.args.grim, "-s", "1", "-t", "ppm", "-"], env=env, timeout=8
        )
        return Image.open(io.BytesIO(data)).convert("RGB")

    def visible(self, image):
        frame = self.picture()
        return frame if np.array_equal(image, np.asarray(frame)) else None

    def paint(self, phase, box=None, count=1):
        x, y, w, h = box or (0, 0, self.bw, self.bh)
        proc = self.window
        assert_running(proc)
        proc.stdin.write(f"{x} {y} {w} {h} {phase} {count}\n".encode())
        stamps = []
        for _ in range(count):
            assert select.select([proc.stdout], [], [], 10)[0], (
                "missing window frame callback"
            )
            data = proc.stdout.readline()
            assert data, "test window lost the display"
            width, height, stamp = map(int, data.split())
            assert (
                abs(width - self.w / self.scale) <= 1
                and abs(height - self.h / self.scale) <= 1
            ), (width, height)
            stamps.append(stamp)
        return stamps

    def move(self, x, y, down=False):
        assert_running(self.pointer)
        self.pointer.stdin.write(f"{x} {y} {int(down)}\n".encode())

    def click(self, x, y):
        self.move(x, y, True)
        self.move(x, y)


class Popup:
    def __init__(
        self,
        display,
        name,
        style,
        width=360,
        height=160,
        radius=10,
        interactive=False,
        panes=1,
        edge=False,
        policy="live",
        label="",
        ui=1,
    ):
        d = self.d = display
        path = self.path = d.root / name
        path.mkdir()
        self.ui = ui
        self.width, self.height, self.radius = (
            math.ceil(width * ui),
            math.ceil(height * ui),
            radius * ui,
        )
        self.contour = width * ui, height * ui
        self.style = style
        opts = "interactive=#true" if interactive else "interactive=#false"
        if panes == 1:
            body = f'style glass=rounded border_radius={radius}\n    text "{label}"'
        else:
            opts += " spacing=14"
            body = "style align=center justify=center gap=6\n"
            pane_width = (width - 6 * panes) // panes
            for i in range(panes):
                body += f'    text "" {{ style width={pane_width} height={height - 24 - i % 2 * 16} glass=rounded border_radius=11 }}\n'
        self.opts, self.body, self.panes = opts, body, panes
        anchor = "pointer" if edge else "bottom"
        config = path / "panel.kdl"
        config.write_text(f"""schema 1
theme background="#00000000" foreground="#ffffff"
view material layout=row {{
    {body}
}}
view main layout=row {{
    text "Open" cursor=pointer {{
        style width="100%" height=40 text_align=center
        actions {{ primary-press popup=material anchor={anchor} gravity=bottom grab=#true {{ size {width} {height}; }}; }}
    }}
}}
output view=main height=40 ui_scale={ui} exclusive_zone=0 edge=top layer=overlay color_policy=compositor-default {{
    glass style={style} popup_backdrop={policy} elements=view {opts}
}}
""")
        self.log = d.root / (name + ".log")
        self.proc = d.launch(
            name,
            [d.args.bar, "run", config],
            GAYBAR_CONTROL_SOCKET=str(path / "socket"),
            WAYLAND_DEBUG="client",
        )

        def ready():
            assert_running(self.proc)
            return self.log.read_text().count(".attach(wl_buffer#") >= 1

        wait(ready, "no initial panel buffer")
        self.before = wait(lambda: self.shown(), "button not visible")
        self.blocked = np.array(d.picture(True)) if name in ("mpd", "clear") else None
        d.click(1 if edge else d.w // 2, round(20 * d.scale * ui))

        def configured():
            assert_running(self.proc)
            s = self.log.read_text()
            if not re.search(r"gaybar_live_glass_group_v2[#@]\d+\.apply\(", s):
                return None
            return re.search(
                r"xdg_popup[#@]\d+\.configure\((-?\d+), (-?\d+), (\d+), (\d+)\)", s
            )

        config = wait(configured, "popup did not configure and commit a lens")
        x, y, w, h = map(int, config.groups())
        assert (w, h) == (self.width, self.height)
        scale = round(d.scale * 120)
        self.x, self.y, self.w, self.h = [(v * scale + 60) // 120 for v in (x, y, w, h)]
        d.move(d.w - 1, d.h - 1)
        self.base = np.array(self.before)
        assert (
            len(
                re.findall(
                    r"gaybar_live_glass_group_v2[#@]\d+\.add\(", self.log.read_text()
                )
            )
            == panes
        )
        print(f"{name} at {self.x},{self.y} size {self.w}x{self.h}", flush=True)

    def shown(self):
        d = self.d
        im = d.picture()
        band = np.asarray(im)[
            0 : round(40 * d.scale * self.ui), d.w // 2 - 40 : d.w // 2 + 40
        ]
        return im if np.any((band > 249).all(axis=2)) else None

    def expected(self, feedback="0 0 0 0 0 0 0 0", direct=False):
        d = self.d
        x, y, w, h = self.x, self.y, self.w, self.h
        kdl = f"""schema 1
view main layout=row {{ style background="#00000000"; text "" }}
output view=main height={self.height} {{
    glass style={self.style} radius={self.radius} {self.opts} {{
        elements {{ - 0 0 {self.contour[0]} {self.contour[1]}; }}
    }}
}}
"""
        if self.panes > 1:
            kdl = f"""schema 1
theme background="#00000000"
view main layout=row {{
    {self.body}
}}
output view=main height={self.height} {{
    glass style={self.style} elements=view {self.opts}
}}
"""
        base = self.blocked if direct else self.base
        spec = f"{self.width} {self.height} {round(120 * d.scale)} {x} {y} {d.w} {d.h}"
        source = d.root / "scene.rgba"
        source.write_bytes(Image.fromarray(base).convert("RGBA").tobytes())
        data = subprocess.check_output(
            [d.args.oracle, "--glass-popup", spec, kdl, source, feedback], timeout=15
        )
        # The client allocates outward, while Smithay rounds the physical
        # viewport to nearest. Only the latter is actually visible.
        scale = round(120 * d.scale)
        stride = (self.width * scale + 119) // 120
        rows = (self.height * scale + 119) // 120
        r = (
            np.frombuffer(data, np.uint8)
            .reshape(rows, stride, 4)[:h, :w]
            .astype(np.int32)
        )
        self.alpha = r[:, :, 3]
        scene = base.copy()
        crop = scene[y : y + h, x : x + w]
        crop[:] = np.minimum(
            255, r[:, :, 2::-1] + (crop * (255 - r[:, :, 3:]) + 127) // 255
        )
        return scene

    def check(self, label, feedback="0 0 0 0 0 0 0 0", direct=False):
        d = self.d
        expected = self.expected(feedback, direct)
        x, y, w, h = self.x, self.y, self.w, self.h
        # An interpolated source is rounded once on the original
        # output and independently when read back by the observer. Keep
        # the native and resampled error budgets separate. Neither case
        # allows the effect to change a single pixel outside the popup.
        resampled = self.d.args.resampled and not direct
        mean_limit, opaque_limit = (0.08, 0.05) if resampled else (0.045, 0.01)
        metrics = {}
        mask = np.ones((d.h, d.w), bool)
        mask[y : y + h, x : x + w] = False

        def compare():
            assert_running(self.proc)
            im = d.picture(direct)
            err = np.abs(np.asarray(im, dtype=np.int16) - expected)
            area = err[y : y + h, x : x + w]
            opaque = area[self.alpha == 255]
            blend = area[self.alpha != 255]
            metrics.update(
                mean=area.mean().item(),
                p99=np.percentile(area, 99).item(),
                peak=area.max().item(),
                outside=err[mask].max().item(),
                opaque_mean=opaque.mean().item(),
                blend_peak=blend.max(initial=0).item(),
            )
            if (
                metrics["outside"]
                or metrics["opaque_mean"] > opaque_limit
                or metrics["mean"] > mean_limit
                or metrics["p99"] > 1
                or metrics["peak"] > 9
                or metrics["blend_peak"] > 3
            ):
                nonlocal failed
                failed = (im, err)
                return None
            return im

        failed = None
        try:
            actual = wait(compare, label + " pixels did not settle", 5)
        except AssertionError:
            if failed:
                im, err = failed
                im.save(self.path / (label + "-actual.png"))
                Image.fromarray(np.clip(err * 6, 0, 255).astype("uint8")).save(
                    self.path / (label + "-errors.png")
                )
                Image.fromarray(expected).save(self.path / (label + "-reference.png"))
            raise
        finally:
            print(f"{label} {metrics}", flush=True)
        d.results.append(
            {
                "case": self.path.name,
                "frame": label,
                "scale": d.scale,
                "resampled": resampled,
                **metrics,
            }
        )
        if d.args.evidence:
            actual.save(self.path / (label + "-actual.png"))
            Image.fromarray(expected).save(self.path / (label + "-reference.png"))
        return np.asarray(actual)[y : y + h, x : x + w]

    def change(self, change):
        phase, box, projected = change
        self.d.paint(phase, box)
        # All edits are below the bar. Retain the foreground button and
        # replace the background with its independent popup-free capture.
        top = self.y
        self.base[top:] = projected[top:]

    def close(self):
        self.d.click(1, self.d.h - 1)
        wait(lambda: "popup_done(" in self.log.read_text(), "popup did not close")
        wait(lambda: self.d.visible(self.base), "glass left pixels after close")
        stop(self.proc)


def test_interaction(d):
    p = Popup(
        d, "pointer-test", "regular appearance=light tint_amount=0.5", interactive=True
    )
    p.check("rest")
    x, y = p.x + p.w // 2, p.y + p.h // 2
    d.move(x, y)
    p.check("hover", "1 180 80 0 0 0 0 0")
    d.move(x, y, True)
    wait(lambda: ", 65536, 65536, 65536)" in p.log.read_text(), "no held frame", 5)
    # Fractional outputs deliver the actual pointer in 24.8 units.
    # Take the event independently of the material request being tested.
    px, py = re.findall(
        r"wl_pointer[#@]\d+\.motion\(\d+, ([.0-9]+), ([.0-9]+)\)", p.log.read_text()
    )[-1]
    p.check("held", f"2 {px} {py} {px} {py} 1 1 1")
    pos = len(p.log.read_text())
    d.move(x, y)
    wait(
        lambda: re.search(
            r"\.apply\([^\n]*, 1, 0, [02], 0\.0+, 0\.0+, 0, 0, 0\)",
            p.log.read_text()[pos:],
        ),
        "release did not settle",
        4,
    )
    p.check("release", "1 180 80 0 0 0 0 0")
    d.move(20, d.h - 30)
    p.check("leave")
    p.close()


def test_terminal(d):
    # Real terminal above a different toplevel, crossing the popup's
    # centerline. Only the terminal's text and background change.
    commands = d.root / "commands"
    os.mkfifo(commands)
    control = os.open(commands, os.O_RDWR | os.O_NONBLOCK)
    d.stack.callback(os.close, control)
    script = r"""
import sys
from os import get_terminal_size
for line in open(sys.argv[1]):
    cols,rows=get_terminal_size()
    color=line.strip()
    output="\x1b[?25l\x1b[H\x1b[48;2;"+color+"m\x1b[2J"
    for i in range(min(rows,10)):
        output+=f"\x1b[{i+1};1H"+(f"{i:02}  Live glass   " if i%2 else "").ljust(cols-1)
    print(output,end="",flush=True)
"""
    terminal = d.launch(
        "foot",
        [
            d.args.foot,
            "-c",
            "/dev/null",
            "-a",
            "glass-sample-terminal",
            sys.executable,
            "-u",
            "-c",
            script,
            str(commands),
        ],
    )

    def set_color(rgb):
        os.write(control, (";".join(map(str, rgb)) + "\n").encode())

        def shown():
            assert_running(terminal)
            frame = d.picture()
            block = np.asarray(frame)[
                int(70 * d.scale) : int(155 * d.scale),
                d.w // 2 + 8 : d.w // 2 + int(170 * d.scale),
            ]
            return frame if np.mean(np.all(block == rgb, axis=2)) > 0.5 else None

        return wait(shown, "terminal did not draw", 5)

    orange = (210, 74, 36)
    blue = (16, 80, 170)
    # Both oracle inputs are actual, popup-free desktop compositions.
    set_color(orange)
    second = np.asarray(set_color(blue))
    set_color(orange)
    p = Popup(d, "terminal", "clear appearance=light tint_amount=0.25")
    before = p.check("orange")
    os.write(control, b"16;80;170\n")
    p.base[int(45 * d.scale) :] = second[int(45 * d.scale) :]
    after = p.check("blue")
    delta = np.abs(before.astype(int) - after).max(axis=2)
    assert np.count_nonzero(delta > 15) > delta.size // 8
    assert not delta[:, : p.w // 4].any()
    p.close()
    stop(terminal)
    wait(
        lambda: d.visible(d.initial),
        "terminal did not leave the scene",
    )


def test_stock(d):
    # The outer compositor is unmodified and intentionally lacks the
    # extension. An explicit live request must fail before mapping a bar.
    config = d.root / "stock.kdl"
    config.write_text(
        "schema 1\nview main layout=row { text ok }\n"
        "output view=main height=40 { glass style=regular interactive=view popup_backdrop=live }\n"
    )
    proc = d.launch(
        "stock",
        [d.args.bar, "run", config],
        WAYLAND_DISPLAY=d.outer.name,
        GAYBAR_CONTROL_SOCKET=str(d.root / "stock.sock"),
    )
    assert proc.wait(15) != 0
    log = (d.root / "stock.log").read_text()
    assert "popup_backdrop=live requires gaybar_live_glass_manager_v2" in log
    assert "surfaces=0" in log


def record_changes(d):
    # Replay exactly the same damage sequence under both live popups.
    # Capture each input first so the expected scene does not depend on
    # any pixel produced by the compositor effect under test.
    top = round(40 * d.scale) + 5
    side = round(d.w / 2 - 180 * d.scale)
    height = round(160 * d.scale) - 10
    patches = (
        (1, (d.w // 2 - 80, top, 160, height)),
        (3, (side - 38, top, 34, height)),
        (5, (d.w - 65, d.h - 80, 60, 60)),
    )
    wait(lambda: d.visible(d.initial), "previous bar did not leave the scene")
    changes = []
    before = d.initial
    for phase, box in patches:
        d.paint(phase, box)
        x, y, w, h = box
        region = np.s_[y : y + h, x : x + w]

        def changed(region=region, previous=before, pixels=w * h):
            actual = np.asarray(d.picture())
            if np.count_nonzero(previous[region] != actual[region]) > pixels:
                return actual
            return None

        after = wait(changed, "an ordinary window update was not presented")
        changes.append((phase, box, after))
        before = after
    d.paint(0)
    wait(lambda: d.visible(d.initial), "could not reset the reference scene")
    return changes


def check_transition(d):
    """Keep the same popup foreground while the bar and its source change."""
    stop(d.window)
    path = d.root / "transition"
    path.mkdir()
    config = path / "wall.kdl"
    config.write_text("""schema 1
theme background="#00000000"
wallpaper {
    output "*" interval="0s" shuffle=#false {
        image "red.png"
        image "blue.png"
        transition enabled=#true style=clear appearance=light motion=sweep duration="2.4s"
    }
}
view material layout=row {
    style glass=rounded border_radius=10
    text ""
}
view main layout=row {
    text "Open" cursor=pointer {
        style width="100%" height=36 text_align=center
        actions { primary-press popup=material anchor=bottom gravity=bottom grab=#true { size 640 200; }; }
    }
}
output view=main height=36 exclusive_zone=height edge=top color_policy=compositor-default {
    glass style=regular appearance=dark radius=15 tint_amount=0.4 interactive=view
}
""")
    red, blue = (224, 37, 48), (32, 85, 223)
    for name, color in (("red", red), ("blue", blue)):
        Image.new("RGB", (32, 32), color).save(path / (name + ".png"))
    sock = str(path / "socket")
    proc = d.launch(
        "switch",
        [d.args.bar, "run", config],
        GAYBAR_CONTROL_SOCKET=sock,
        WAYLAND_DEBUG="client",
    )
    trace = d.root / "switch.log"

    def frame():
        assert_running(proc)
        return d.picture()

    def ready():
        im = frame()
        return im.getpixel((50, 250)) == red and im.getpixel((50, 18)) != red

    wait(ready, "wallpaper not ready")
    d.click(d.w // 2, 18)

    def applied():
        return re.search(
            r"gaybar_live_glass_group_v2[#@]\d+\.apply\((wl_surface[#@]\d+),",
            trace.read_text(),
        )

    surface = wait(applied, "no auto-delegated popup").group(1)
    d.move(2, d.h - 1)

    def sample():
        im = frame()
        return [
            [im.getpixel((x, y)) for x in (d.w // 2 - 200, d.w // 2 + 200)]
            for y in (18, 136, 300)
        ]

    def is_red(rgb):
        return rgb[0] > rgb[2] + 32

    def is_blue(rgb):
        return rgb[2] > rgb[0] + 32

    def settled(color, test):
        bar, glass, wall = sample()
        return (
            wall == [color, color]
            and all(map(test, bar + glass))
            and all(c != color for c in bar + glass)
        )

    wait(lambda: settled(red, is_red), "missing initial glass")
    # Let the entry hover finish, then require the same popup attachment
    # across both switches, even while the background is animating.
    time.sleep(0.4)
    old = trace.read_text()
    assert surface + ".attach(wl_buffer" in old
    for color, before, after in [(blue, is_red, is_blue), (red, is_blue, is_red)]:
        subprocess.run(
            [d.args.bar, "wallpaper", "next"],
            env=d.env | {"GAYBAR_CONTROL_SOCKET": sock},
            check=True,
            timeout=10,
        )

        def crossing():
            bar, glass, wall = sample()
            return all(
                (before(a) and after(b)) or (before(b) and after(a))
                for a, b in (bar, glass, wall)
            )

        wait(
            crossing,
            "bar, lens and wallpaper did not show the moving boundary together",
            8,
        )
        wait(lambda: settled(color, after), "missing settled glass")
    trace_after = trace.read_text()[len(old) :]
    assert surface + ".attach(" not in trace_after and ".apply(" not in trace_after
    assert "frame failed" not in trace_after
    d.click(1, d.h - 2)
    wait(lambda: "popup_done(" in trace.read_text(), "popup did not close")
    stop(proc)
    print(
        "One delegated popup tracked both wallpaper switches without another foreground buffer."
    )


def check_pressure(d):
    """A denied optical pass must not leave a foreground or spin at idle."""
    size = "regular appearance=dark tint_amount=0.4"
    big = Popup(d, "denied", size, width=640, height=400, label="Foreground")
    wait(
        lambda: "popup_done(" in big.log.read_text(), "no dismissal on exhausted budget"
    )
    assert_running(big.proc)
    trace = (d.root / "inner.log").read_text()
    assert "dismissing popup after live material failure" in trace
    assert trace.count("failed to render live popup glass") == 2
    assert big.log.read_text().count(".apply(") == 1
    wait(lambda: d.visible(big.base), "failed effect left a visible foreground")
    stop(big.proc)
    # The same registry, budget and GPU must admit a subsequent smaller popup.
    small = Popup(d, "readmitted", size, width=96, height=48, policy="auto")
    small.check("readmitted")
    small.close()


def run(d):
    test_stock(d)
    test_terminal(d)
    test_interaction(d)
    if d.scale == 1 and not d.args.resampled:
        # Exercise UI scaling independently of output scale. A 322.5-unit
        # lens keeps its fractional boundary inside a 323-pixel raster.
        for ui, height in ((1.25, 258), (2, 255)):
            popup = Popup(
                d,
                f"ui-{ui}",
                "regular appearance=dark tint_amount=0.4",
                width=296,
                height=height,
                policy="auto",
                ui=ui,
            )
            popup.check("fractional-boundary")
            popup.close()
    for panes in (2, 10):
        p = Popup(
            d,
            f"merged-{panes}",
            "regular appearance=light tint_amount=0.75",
            panes=panes,
        )
        p.check("group")
        p.close()
    p = Popup(
        d,
        "edge",
        "clear appearance=dark tint_amount=1",
        width=296,
        height=256,
        edge=True,
    )
    p.check("clipped-source")
    p.close()
    inside_edit, edge_edit, far_edit = record_changes(d)
    for name, style in (
        ("mpd", "regular appearance=dark tint_amount=0.4"),
        ("clear", "clear appearance=light tint_amount=0"),
    ):
        popup = Popup(d, name, style)
        x, y, w, h = popup.x, popup.y, popup.w, popup.h
        popup.before.save(popup.path / "before.png")
        lens = popup.check("opened")
        assert not popup.blocked[y : y + h, x : x + w].any()
        blocked_lens = popup.check("masked", direct=True)
        assert np.abs(lens.astype(int) - blocked_lens).mean() > 10
        popup.change(inside_edit)
        inside = popup.check("inside")
        assert np.count_nonzero(inside != lens) > w * h // 10
        assert np.array_equal(blocked_lens, popup.check("masked-update", direct=True))
        edge_delta = (inside_edit[2] != edge_edit[2]).any(axis=2)
        assert edge_delta.any() and not edge_delta[y : y + h, x : x + w].any()
        popup.change(edge_edit)
        adjacent = popup.check("adjacent")
        if name == "mpd":
            assert np.count_nonzero(adjacent != inside) > h
        popup.change(far_edit)
        assert np.array_equal(popup.check("outside"), adjacent)
        assert popup.log.read_text().count(".apply(") == 1, "popup itself resubmitted"
        popup.close()
        d.paint(0)
        wait(lambda: d.visible(d.initial), "scene did not return")


def session(args, scale, destination):
    # Keep the runtime directory short for AF_UNIX addresses even with
    # a long evidence path. Copy only test artifacts after shutdown.
    with tempfile.TemporaryDirectory(prefix="gb-live-") as tmp:
        root = Path(tmp)
        try:
            with ExitStack() as stack:
                d = Display(args, stack, root, scale)
                if args.demo:
                    return
                if args.transition:
                    check_transition(d)
                    return
                if args.pressure:
                    check_pressure(d)
                else:
                    run(d)
                (root / "metrics.json").write_text(
                    json.dumps(d.results, indent=2) + "\n"
                )
                print(
                    f"Passed {len(d.results)} comparisons at scale {scale:g}",
                    flush=True,
                )
        finally:
            if destination:
                for item in root.rglob("*"):
                    if (
                        item.suffix not in {".png", ".kdl", ".log", ".json"}
                        or not item.is_file()
                    ):
                        continue
                    path = destination / item.relative_to(root)
                    path.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(item, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("bar", "niri", "window", "click", "oracle"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--outer", default="niri")
    parser.add_argument("--foot", default="foot")
    parser.add_argument("--weston", default="weston")
    parser.add_argument("--grim", default="grim")
    parser.add_argument(
        "--niri-tests", type=Path, help="also run the compositor unit and EGL tests"
    )
    parser.add_argument(
        "--sample", type=Path, default=Path("examples/glass-live-popup.kdl")
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--transition",
        action="store_true",
        help="verify moving wallpaper beneath the bar and an idle live popup",
    )
    mode.add_argument(
        "--pressure",
        action="store_true",
        help="exercise budget denial, idle retry, dismissal and readmission",
    )
    mode.add_argument(
        "--demo",
        action="store_true",
        help="open a visible, separate Wayland session with a sample bar",
    )
    mode.add_argument(
        "--matrix",
        action="store_true",
        help="check ten scales and two resampled windows",
    )
    parser.add_argument("--scale", type=float, help="single output scale (default 1)")
    parser.add_argument(
        "--resampled", action="store_true", help="exercise a scaled client buffer"
    )
    parser.add_argument(
        "--evidence", type=Path, help="new directory for images, logs and metrics"
    )
    args = parser.parse_args()
    if (args.transition or args.pressure) and (
        args.scale is not None or args.resampled
    ):
        parser.error("this check uses a fixed output and scale")
    if args.matrix and (args.scale is not None or args.resampled):
        parser.error("--matrix selects its own scales and window sizes")
    if args.scale is not None and (not math.isfinite(args.scale) or args.scale <= 0):
        parser.error("the output scale must be finite and positive")
    if args.demo and args.resampled:
        parser.error("--resampled only applies to the measurement window")
    if args.evidence:
        args.evidence.mkdir(exist_ok=False, parents=True, mode=0o700)
    if args.niri_tests and not args.demo:
        subprocess.run(
            [
                args.niri_tests,
                "render_helpers::live_glass::tests::",
                "--test-threads",
                "1",
            ],
            check=True,
        )
    if args.matrix:
        for units in (120, 135, 144, 150, 156, 160, 180, 192, 210, 240):
            dest = args.evidence / f"scale-{units}" if args.evidence else None
            session(args, units / 120, dest)
        args.resampled = True
        for units in (156, 210):
            dest = args.evidence / f"resampled-{units}" if args.evidence else None
            session(args, units / 120, dest)
    else:
        session(args, round((args.scale or 1) * 120) / 120, args.evidence)


if __name__ == "__main__":
    main()
