#!/usr/bin/env python3
"""Check Wayland wallpaper startup when the fractional suggestion comes after mapping or never arrives."""

from array import array
from contextlib import ExitStack
from pathlib import Path
import argparse
import fcntl
import json
import os
import socket
import struct
import subprocess
import threading
import time
from import_v6 import Compositor
from source_quality import material_plan
from visual import stop


class DelayedScale(Compositor):
    def __init__(self, *args, mode):
        super().__init__(*args)
        self.case = mode
        if mode == "core3":
            self.globals[1] = ("wl_compositor", 3)
        self.events = threading.RLock()
        self.output = 0
        self.suggestion = 0
        self.offers = []
        self.current = {}
        self.surface_buffer = {}
        self.presented = []
        self.unsupported = False

    def event(self, obj, name, *args):
        if self.ids[obj] == "wp_fractional_scale_v1" and name == "preferred_scale":
            self.suggestion = obj
            if self.case in ("early", "precedence", "core3"):
                super().event(obj, name, 120 if self.case == "core3" else 150)
            return
        if self.ids[obj] == "wl_output" and name == "scale":
            self.output = obj
            if self.case in ("no-hints", "core3"):
                return
            args = (2,)
        if self.ids[obj] == "zwlr_layer_surface_v1" and name == "configure":
            args = (args[0], 127, 67)
        if self.ids[obj] == "zwp_linux_buffer_params_v1" and name == "created":
            self.current[args[0]] = self.offers[-1]
        super().event(obj, name, *args)

    def change(self, obj, name, *args):
        with self.events:
            super().event(obj, name, *args)

    def request(self, obj, opcode, payload):
        with self.events:
            self.request_locked(obj, opcode, payload)

    def request_locked(self, obj, opcode, payload):
        interface = self.ids[obj]
        name = self.schema[interface][0][opcode].get("name")
        if interface == "zwp_linux_buffer_params_v1" and name == "create":
            self.offers.append(struct.unpack_from("<II", payload))
        if (
            interface == "wl_surface"
            and name == "damage_buffer"
            and self.case == "core3"
        ):
            self.unsupported = True
        if interface == "wl_surface" and name == "attach":
            self.surface_buffer[obj] = struct.unpack_from("<I", payload)[0]
        super().request(obj, opcode, payload)
        if (
            interface == "wl_surface"
            and name == "commit"
            and (buf := self.surface_buffer.pop(obj, 0))
        ):
            self.presented.append(self.current[buf])
            if self.case == "after-map" and len(self.presented) == 1:
                super().event(self.suggestion, "preferred_scale", 150)


def stage(ctl, encoded, base):
    with ExitStack() as st:
        plan = os.memfd_create("scale-plan", os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
        st.callback(os.close, plan)
        os.write(plan, encoded)
        fcntl.fcntl(
            plan,
            fcntl.F_ADD_SEALS,
            fcntl.F_SEAL_WRITE
            | fcntl.F_SEAL_GROW
            | fcntl.F_SEAL_SHRINK
            | fcntl.F_SEAL_SEAL,
        )
        directory = os.open(base, os.O_DIRECTORY | os.O_CLOEXEC)
        st.callback(os.close, directory)
        rx, tx = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        st.enter_context(rx)
        st.enter_context(tx)
        ctl.sendmsg(
            [bytes([1])],
            [
                (
                    socket.SOL_SOCKET,
                    socket.SCM_RIGHTS,
                    array("i", [plan, directory, tx.fileno()]),
                )
            ],
        )
        tx.close()
        rx.settimeout(20)
        status = struct.unpack("=i", rx.recv(4))[0]
        if status == 0:
            ctl.send(bytes([2]))
        return status


def run(args, root, mode):
    root.mkdir()
    runtime = root / "run"
    runtime.mkdir(mode=0o700)
    server = DelayedScale(
        runtime / "controlled",
        args.render_node,
        args.repo,
        "accept",
        args.core_xml,
        mode=mode,
    )
    thread = threading.Thread(target=server.run, daemon=True)
    thread.start()
    env = os.environ | dict(
        XDG_RUNTIME_DIR=str(runtime),
        XDG_CACHE_HOME=str(root / "cache"),
        WAYLAND_DISPLAY="controlled",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "absent"),
        WAYLAND_DEBUG="client",
    )
    env.pop("WAYLAND_SOCKET", None)
    with ExitStack() as stack:
        host, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stack.enter_context(host)
        stack.enter_context(child)
        log = stack.enter_context((root / "client.log").open("wb"))
        process = subprocess.Popen(
            [args.worker, "--serve"],
            env=env,
            stdin=child,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, process)
        child.close()
        src = Path(__file__).with_name("fixtures") / "a.png"
        status = stage(host, material_plan(src, 2, 0, "discrete"), root)
        expect = {
            "after-map": [(254, 134), (159, 84)],
            "integer-only": [(254, 134)],
            "no-hints": [(127, 67)],
            "early": [(159, 84)],
            "integer-change": [(254, 134), (381, 201)],
            "precedence": [(159, 84), (191, 101)],
            "core3": [],
        }[mode]

        def await_frames(n):
            deadline = time.monotonic() + args.timeout
            while (
                len(server.presented) < n
                and time.monotonic() < deadline
                and not server.error
            ):
                time.sleep(0.02)

        pre_done = None
        post_done = None
        if status == 0:
            await_frames(1)
            if server.presented and mode in ("integer-change", "precedence"):
                server.change(server.output, "scale", 3)
                time.sleep(0.3)
                pre_done = list(server.presented)
                server.change(server.output, "done")
                if mode == "precedence":
                    time.sleep(0.3)
                    post_done = list(server.presented)
                    server.change(server.suggestion, "preferred_scale", 180)
            await_frames(len(expect))
        host.close()
        rc = process.wait(timeout=10)
    thread.join(1)
    result = dict(
        mode=mode,
        status=status,
        exit=rc,
        offers=server.offers,
        presented=server.presented,
        invalid_damage=server.unsupported,
        pre_done=pre_done,
        post_done=post_done,
        error=server.error,
    )
    print(result, flush=True)
    assert not server.error
    if not args.observe:
        if mode in ("integer-change", "precedence"):
            assert pre_done == expect[:1]
            if mode == "precedence":
                assert post_done == expect[:1]
        if mode == "core3":
            assert status == -19 and rc != 0 and not server.offers
        assert (
            (status < 0) == (mode == "core3")
            and not server.unsupported
            and server.presented == expect
        ), result
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--worker", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--repo", type=Path, default=Path.cwd())
    p.add_argument("--core-xml", type=Path, required=True)
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--timeout", type=float, default=4)
    p.add_argument("--observe", action="store_true")
    p.add_argument(
        "--cases",
        nargs="+",
        choices=[
            "core3",
            "early",
            "after-map",
            "integer-only",
            "no-hints",
            "integer-change",
            "precedence",
        ],
        default=[
            "core3",
            "early",
            "after-map",
            "integer-only",
            "no-hints",
            "integer-change",
            "precedence",
        ],
    )
    a = p.parse_args()
    root = a.output.resolve()
    root.mkdir()
    data = [run(a, root / mode, mode) for mode in a.cases]
    (root / "summary.json").write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
