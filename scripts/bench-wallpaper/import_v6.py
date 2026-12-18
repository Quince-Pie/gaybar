#!/usr/bin/env python3
from __future__ import annotations
from array import array
from contextlib import ExitStack
import argparse, json, os, socket, struct, subprocess, threading, time, traceback
from pathlib import Path
from xml.etree import ElementTree as E

S = struct.Struct("<I")


def variable(data):
    return S.pack(len(data)) + data + bytes((-len(data)) % 4)


def string(text):
    return variable(text.encode() + b"\0")


class Compositor:
    def __init__(self, socket_path, drmnode, repo, mode, core_xml):
        core = (
            Path(
                subprocess.check_output(
                    ["pkg-config", "--variable=pkgdatadir", "wayland-server"], text=True
                ).strip()
            )
            / "wayland.xml"
        )
        if core_xml is not None:
            core = core_xml
        if not core.is_file():
            raise RuntimeError(
                "Supply --core-xml pointing to protocol/wayland.xml in the Wayland source."
            )
        files = [
            core,
            *[
                repo / "protocol" / f"{n}.xml"
                for n in (
                    "linux-dmabuf-v1",
                    "fractional-scale-v1",
                    "viewporter",
                    "wlr-layer-shell-unstable-v1",
                )
            ],
        ]
        self.schema = {}
        for path in files:
            for iface in E.parse(path).findall("interface"):
                self.schema[iface.get("name")] = (
                    iface.findall("request"),
                    {
                        x.get("name"): (i, x)
                        for i, x in enumerate(iface.findall("event"))
                    },
                )
        self.ids = {1: "wl_display"}
        self.globals = {
            i: v
            for i, v in enumerate(
                [
                    ("wl_compositor", 6),
                    ("zwlr_layer_shell_v1", 4),
                    ("wl_output", 4),
                    ("wp_viewporter", 1),
                    ("wp_fractional_scale_manager_v1", 1),
                    ("zwp_linux_dmabuf_v1", 6),
                ],
                1,
            )
        }
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.bind(str(socket_path))
        self.socket.listen()
        self.mode = mode
        self.device = os.stat(drmnode).st_rdev
        self.stream = b""
        self.fds = []
        self.info = {}
        self.params = {}
        self.layers = {}
        self.pending = {}
        self.configured = set()
        self.callbacks = {}
        self.imports = []
        self.commits = 0
        self.done = None
        self.server_next = 0xFF000000
        self.error = None

    def event(self, obj, name, *args):
        iface = self.ids[obj]
        opcode, xml = self.schema[iface][1][name]
        body = b""
        fds = []
        for a, v in zip(xml.findall("arg"), args, strict=True):
            t = a.get("type")
            if t == "string":
                body += string(v)
            elif t == "int":
                body += struct.pack("<i", v)
            elif t == "array":
                body += variable(v)
            elif t == "fd":
                fds.append(v)
            else:
                body += S.pack(v)
        msg = struct.pack("<II", obj, ((8 + len(body)) << 16) | opcode) + body
        if fds:
            self.c.sendmsg(
                [msg], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array("i", fds))]
            )
        else:
            self.c.sendall(msg)

    def delete(self, obj):
        self.ids.pop(obj, None)
        if obj < 0xFF000000:
            self.event(1, "delete_id", obj)

    def feedback(self, fb):
        # Two disjoint capabilities test sampling target selection, with a truly
        # legal scanout-first and a usable lower-priority sampleable allocation.
        xr = 0x34325258
        ar = 0x34325241
        fd = os.memfd_create("test-format-table")
        os.write(fd, struct.pack("<IIQIIQ", xr, 0, 0, ar, 0, 0))
        self.event(fb, "format_table", fd, 32)
        os.close(fd)
        for flag, ix in [(1, 0), (2, 1)]:
            self.event(fb, "tranche_target_device", struct.pack("Q", self.device))
            self.event(fb, "tranche_flags", flag)
            self.event(fb, "tranche_formats", struct.pack("H", ix))
            self.event(fb, "tranche_done")
        self.event(fb, "done")

    def request(self, obj, op, payload):
        iface = self.ids[obj]
        xml = self.schema[iface][0][op]
        name = xml.get("name")
        args = []
        pos = 0
        if iface == "wl_registry" and name == "bind":
            glob, n = struct.unpack_from("<II", payload)
            interface = payload[8 : 8 + n - 1].decode()
            ver, new = struct.unpack_from("<II", payload, 8 + (n + 3) // 4 * 4)
            assert self.globals[glob][0] == interface
            self.ids[new] = interface
            if interface == "wl_output":
                self.event(new, "geometry", 0, 0, 300, 160, 0, "test", "V6", 0)
                self.event(new, "mode", 3, 1280, 720, 60000)
                self.event(new, "scale", 1)
                self.event(new, "name", "V6-1")
                self.event(new, "description", "controlled v6 fixture")
                self.event(new, "done")
            return
        for a in xml.findall("arg"):
            t = a.get("type")
            if t == "fd":
                args.append(self.fds.pop(0))
                continue
            u = S.unpack_from(payload, pos)[0]
            pos += 4
            if t in ("string", "array"):
                val = payload[pos : pos + u]
                pos += (u + 3) // 4 * 4
                if t == "string":
                    val = val[:-1].decode()
            elif t == "int" and u >= 2**31:
                val = u - 2**32
            else:
                val = u
            args.append(val)
            if t == "new_id":
                self.ids[u] = a.get("interface")
        assert pos == len(payload), (iface, name, pos, len(payload))
        if name in ("destroy", "release"):
            self.delete(obj)
            return
        if iface == "wl_display":
            new = args[0]
            if name == "sync":
                self.event(new, "done", 1)
                self.delete(new)
            elif name == "get_registry":
                for key, (iface, version) in self.globals.items():
                    self.event(new, "global", key, iface, version)
        elif iface == "zwp_linux_dmabuf_v1" and name in (
            "get_default_feedback",
            "get_surface_feedback",
        ):
            self.feedback(args[0])
        elif iface == "zwp_linux_dmabuf_v1" and name == "create_params":
            self.params[args[0]] = {"target": None, "modifiers": []}
        elif iface == "wp_fractional_scale_manager_v1":
            self.event(args[0], "preferred_scale", 120)
        elif iface == "zwlr_layer_shell_v1" and name == "get_layer_surface":
            self.layers[args[1]] = args[0]
        elif iface == "zwp_linux_buffer_params_v1":
            info = self.params[obj]
            if name == "add":
                os.close(args[0])
                info["modifiers"].append((args[4] << 32) | args[5])
            elif name == "set_sampling_device":
                info["target"] = struct.unpack("Q", args[0])[0]
            elif name in ("create", "create_immed"):
                immediate = name == "create_immed"
                fmt = args[3 if immediate else 2]
                info = info | {
                    "format": hex(fmt),
                    "request": name,
                    "sampling_target": info["target"],
                }
                assert info["target"] in (None, self.device)
                acceptable = (
                    self.mode == "accept"
                    or (self.mode == "reject-first" and fmt != 0x34325258)
                    or (
                        self.mode == "reject-target"
                        and fmt != 0x34325258
                        and info["target"] is None
                    )
                )
                info["success"] = acceptable
                self.imports.append(info)
                print(info, flush=True)
                if not acceptable:
                    if immediate:
                        self.event(
                            1,
                            "error",
                            obj,
                            7,
                            "fixture refused valid, unsupported import",
                        )
                        self.done = "fatal"
                        return
                    self.event(obj, "failed")
                    return
                if not immediate:
                    bid = self.server_next
                    self.server_next += 1
                    self.ids[bid] = "wl_buffer"
                    self.event(obj, "created", bid)
            else:
                raise RuntimeError((iface, name))
        elif iface == "wl_surface":
            if name == "frame":
                self.callbacks.setdefault(obj, []).append(args[0])
            elif name == "attach":
                self.pending[obj] = args[0]
            elif name == "commit":
                if obj not in self.configured and obj in self.layers:
                    self.configured.add(obj)
                    self.event(self.layers[obj], "configure", 7, 1280, 720)
                if buf := self.pending.pop(obj, 0):
                    self.commits += 1
                    self.event(buf, "release")
                    print("committed", self.commits, flush=True)
                for cb in self.callbacks.pop(obj, []):
                    self.event(cb, "done", int(time.monotonic() * 1000) % (2**32))
                    self.delete(cb)

    def run(self):
        try:
            with self.socket:
                self.c, addr = self.socket.accept()
                with self.c:
                    while not self.done:
                        chunk, anc, flags, addr = self.c.recvmsg(
                            65536, socket.CMSG_SPACE(256 * 4)
                        )
                        if not chunk:
                            break
                        for _, typ, data in anc:
                            if typ == socket.SCM_RIGHTS:
                                f = array("i")
                                f.frombytes(data)
                                self.fds.extend(f)
                        self.stream += chunk
                        while len(self.stream) >= 8 and not self.done:
                            oid, word = struct.unpack_from("<II", self.stream)
                            size = word >> 16
                            if len(self.stream) < size:
                                break
                            packet = self.stream[8:size]
                            self.stream = self.stream[size:]
                            self.request(oid, word & 0xFFFF, packet)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except BaseException:
            self.error = traceback.format_exc()
        finally:
            for fd in self.fds:
                os.close(fd)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("worker", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument(
        "mode", choices=["accept", "reject-first", "reject-target", "reject-all"]
    )
    p.add_argument("--repo", type=Path, default=Path.cwd())
    p.add_argument("--render-node", default="/dev/dri/renderD128")
    p.add_argument("--core-xml", type=Path)
    p.add_argument("--require-recovery", action="store_true")
    a = p.parse_args()
    root = a.output.resolve()
    root.mkdir(parents=True)
    runtime = root / "run"
    runtime.mkdir(mode=0o700)
    env = os.environ | dict(
        XDG_RUNTIME_DIR=str(runtime),
        XDG_CACHE_HOME=str(root / "cache"),
        WAYLAND_DISPLAY="controlled",
        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "absent"),
        WAYLAND_DEBUG="client",
        GAYBAR_WALLPAPER_VALIDATION="1",
        VK_LAYER_VALIDATE_SYNC="1",
    )
    server = Compositor(
        runtime / "controlled", a.render_node, a.repo, a.mode, a.core_xml
    )
    t = threading.Thread(target=server.run, daemon=True)
    t.start()
    # The worker receives exactly the same sealed plan protocol as the deployed parent.
    import sys

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from visual import plan, stage, stop

    source = Path(__file__).resolve().parent / "fixtures/a.png"
    with ExitStack() as stack:
        a1, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stack.enter_context(a1)
        stack.enter_context(b)
        log = stack.enter_context((root / "client.log").open("wb"))
        worker = subprocess.Popen(
            [str(a.worker), "--serve"],
            env=env,
            stdin=b,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        b.close()
        stack.callback(stop, worker)
        stage(a1, plan("discrete", [source], False), root)
        end = time.monotonic() + 15
        while (
            not server.error
            and not server.commits
            and worker.poll() is None
            and time.monotonic() < end
        ):
            if a.mode == "reject-all" and len(server.imports) >= 6:
                time.sleep(0.3)
                break
            time.sleep(0.03)
        a1.close()
        rc = worker.wait(timeout=8)
    t.join(2)
    record = dict(
        mode=a.mode,
        imports=server.imports,
        commits=server.commits,
        exit=rc,
        error=server.error,
    )
    print(record)
    (root / "result.json").write_text(json.dumps(record, indent=2))
    assert not server.error, server.error
    if a.mode == "reject-all":
        assert server.commits == 0 and rc == 0
        assert len(server.imports) == 6 and all(
            not x["success"] for x in server.imports
        ), server.imports
    elif a.mode == "accept" or a.require_recovery:
        assert server.commits >= 1 and rc == 0
    if a.mode == "reject-target":
        assert [x["target"] for x in server.imports[:3]] == [None, server.device, None]


if __name__ == "__main__":
    main()
