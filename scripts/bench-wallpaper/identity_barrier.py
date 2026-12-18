#!/usr/bin/env python3
"""Exercise wallpaper replacement when a newly announced v4 output has not reported its name."""

from array import array
from contextlib import ExitStack
from pathlib import Path
import argparse
import fcntl
import json
import os
import select
import socket
import struct
import subprocess
import threading
from import_v6 import Compositor
from visual import stop, string


class DeferredOutput(Compositor):
    def __init__(self, *args, before_prepare):
        super().__init__(*args)
        self.lock = threading.RLock()
        self.bound = threading.Event()
        self.imported = threading.Event()
        self.deferred = None
        self.found_registry = 0
        self.extra_global = 302
        self.extra_proxy = 0
        self.extra_layers = set()
        self.targets = {}
        self.visible = []
        self.before_prepare = before_prepare
        self.extra_imported = False

    def announce(self):
        with self.lock:
            self.globals[self.extra_global] = ("wl_output", 4)
            self.event(self.found_registry, "global", self.extra_global, "wl_output", 4)

    def resolve_name(self, name):
        with self.lock:
            if name is None:
                self.event(self.found_registry, "global_remove", self.extra_global)
                del self.globals[self.extra_global]
            else:
                self.event(self.extra_proxy, "name", name)
                self.event(
                    self.extra_proxy, "description", "deliberately delayed identity"
                )
                self.event(self.extra_proxy, "done")

    def release_import(self):
        with self.lock:
            replay = self.deferred
            self.deferred = None
            assert replay is not None
            super().request(*replay)
            self.extra_imported = True

    def event(self, obj, name, *args):
        if name == "configure" and obj in self.extra_layers:
            args = (args[0], 512, 304)
        super().event(obj, name, *args)

    def request(self, obj, opcode, payload):
        with self.lock:
            interface = self.ids[obj]
            name = self.schema[interface][0][opcode].get("name")
            if interface == "wl_display" and name == "get_registry":
                self.found_registry = struct.unpack_from("<I", payload)[0]
            if interface == "wl_registry" and name == "bind":
                glob, size = struct.unpack_from("<II", payload)
                if glob == self.extra_global:
                    _, new = struct.unpack_from("<II", payload, 8 + (size + 3) // 4 * 4)
                    self.ids[new] = "wl_output"
                    self.extra_proxy = new
                    self.event(new, "geometry", 1280, 0, 100, 50, 0, "test", "late", 0)
                    self.event(new, "mode", 3, 512, 304, 60000)
                    self.event(new, "scale", 1)
                    self.bound.set()
                    return
            if interface == "zwlr_layer_shell_v1" and name == "get_layer_surface":
                layer, surf, target = struct.unpack_from("<III", payload)
                self.targets[surf] = target
                if self.extra_proxy and target == self.extra_proxy:
                    self.extra_layers.add(layer)
            if interface == "zwp_linux_buffer_params_v1" and name == "create":
                width, height = struct.unpack_from("<II", payload)
                if width == 512 and height == 304 and not self.extra_imported:
                    assert not self.deferred
                    self.deferred = (obj, opcode, payload)
                    self.imported.set()
                    return
                if (
                    self.before_prepare
                    and self.extra_global not in self.globals
                    and not self.extra_proxy
                ):
                    self.announce()
            if interface == "wl_surface" and name == "commit" and self.pending.get(obj):
                self.visible.append(self.targets[obj])
            super().request(obj, opcode, payload)


def replace_plan(ctl, encoded, base, stack):
    plan = os.memfd_create("replace-plan", os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING)
    stack.callback(os.close, plan)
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
    stack.callback(os.close, directory)
    rx, tx = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    stack.enter_context(rx)
    with tx:
        ctl.sendmsg(
            [bytes([5])],
            [
                (
                    socket.SOL_SOCKET,
                    socket.SCM_RIGHTS,
                    array("i", [plan, directory, tx.fileno()]),
                )
            ],
        )
    rx.settimeout(30)
    return rx


def present(ctl, stack):
    rx, tx = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    stack.enter_context(rx)
    with tx:
        ctl.sendmsg(
            [bytes([6])],
            [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array("i", [tx.fileno()]))],
        )
    rx.settimeout(30)
    return rx


def plan(rules):
    gpu = string("discrete")
    payload = gpu
    for name, path in rules:
        source = string(path)
        label = string(name)
        payload += (
            struct.pack(
                "<QQII4sBBBBf4x", 0, 1_000_000, len(label), 1, bytes(4), 0, 0, 1, 0, 0.5
            )
            + label
        )
        payload += struct.pack("<IBBxx", len(source), 2, 0) + source
    return (
        struct.pack("<IIII", 0x32505747, 16 + len(payload), len(rules), len(gpu))
        + payload
    )


def held(sock, seconds, what):
    if select.select([sock], [], [], seconds)[0]:
        reply = sock.recv(4)
        raise AssertionError(f"{what} arrived before its prerequisite: {reply!r}")


def run(args, out, when, how):
    out.mkdir()
    runtime = out / "run"
    runtime.mkdir(mode=0o700)
    server = DeferredOutput(
        runtime / "controlled",
        args.render_node,
        args.repo,
        "accept",
        args.core_xml,
        before_prepare=when == "prepare",
    )
    thread = threading.Thread(target=server.run, daemon=True)
    thread.start()
    env = os.environ | dict(
        XDG_RUNTIME_DIR=str(runtime),
        XDG_CACHE_HOME=str(out / "cache"),
        WAYLAND_DISPLAY="controlled",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(out / "absent"),
        WAYLAND_DEBUG="client",
    )
    env.pop("WAYLAND_SOCKET", None)
    with ExitStack() as stack:
        one, two = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stack.enter_context(one)
        stack.enter_context(two)
        log = stack.enter_context((out / "client.log").open("wb"))
        worker = subprocess.Popen(
            [args.worker, "--serve"],
            env=env,
            stdin=two,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        stack.callback(stop, worker)
        two.close()
        f = Path(__file__).with_name("fixtures")
        rules = [
            ("V6-1", f / "a.png"),
            ("*" if how == "wildcard" else "MATCH", f / "b.png"),
        ]
        ready = replace_plan(one, plan(rules), out, stack)
        if when == "present":
            assert ready.recv(4) == bytes(4)
            assert not server.visible
            server.announce()
        assert server.bound.wait(30), server.error
        reply = ready if when == "prepare" else present(one, stack)
        held(
            reply, 1.5 if when == "prepare" else 0.4, f"{when} reply with unknown name"
        )
        assert not server.visible
        name = (
            None if how == "remove" else "UNMATCHED" if how == "unmatched" else "MATCH"
        )
        server.resolve_name(name)
        selected = how in {"exact", "wildcard"}
        if selected:
            assert server.imported.wait(20), server.error
            held(reply, 0.25, f"{when} reply before selected import")
            assert not server.visible
            server.release_import()
        assert reply.recv(4) == bytes(4), server.error
        if when == "prepare":
            assert not server.visible
            assert present(one, stack).recv(4) == bytes(4)
        assert len(server.visible) == 1 + int(selected), (server.visible, server.error)
        assert (server.extra_proxy in server.visible) == selected
        assert server.extra_imported == selected
        one.close()
        assert worker.wait(timeout=10) == 0
    thread.join(2)
    assert not server.error, server.error
    return dict(
        stage=when,
        resolution=how,
        visible=server.visible,
        delayed_output=server.extra_proxy,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--worker", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--repo", type=Path, default=Path.cwd())
    p.add_argument("--core-xml", type=Path, required=True)
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument(
        "--stages",
        nargs="+",
        choices=["prepare", "present"],
        default=["prepare", "present"],
    )
    p.add_argument(
        "--resolutions",
        nargs="+",
        choices=["exact", "wildcard", "unmatched", "remove"],
        default=["exact", "wildcard", "unmatched", "remove"],
    )
    a = p.parse_args()
    out = a.output.resolve()
    out.mkdir()
    results = []
    for stage in a.stages:
        for resolution in a.resolutions:
            r = run(a, out / f"{stage}-{resolution}", stage, resolution)
            results.append(r)
            print(r, flush=True)
    (out / "results.json").write_text(json.dumps(results, indent=2) + "\n")


if __name__ == "__main__":
    main()
