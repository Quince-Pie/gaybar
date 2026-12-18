#!/usr/bin/env python3
"""Verify source changes and decoder epochs through the public KDL and Wayland interfaces."""

import argparse
from contextlib import ExitStack, contextmanager
from io import BytesIO
import json
import mmap
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import zlib

from PIL import Image

from session import kdl, playlist, wait
from visual import private_session, stop


RED = (255, 0, 0)
BLUE = (0, 0, 255)


def solid_png(color):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    width = height = 96
    data = (b"\0" + bytes(color) * width) * height
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(data, 0)) + chunk(b"IEND", b""))


def alias_inputs():
    valid = solid_png(RED)
    yield "png", valid, 0, b"BADimage"
    stream = BytesIO()
    Image.new("RGB", (64, 64), RED).save(stream, format="JPEG")
    encoded = stream.getvalue()
    comment = b"x" * 8192
    jpeg = encoded[:2] + b"\xff\xfe" + struct.pack(">H", len(comment) + 2) + comment + encoded[2:]
    yield "jpeg", jpeg, jpeg.index(b"\xff\xc0") + 5, bytes(4)

    offset = 8 + 65536
    tags = ((256, 4, 1, 256), (257, 4, 1, 256), (258, 3, 1, 8), (259, 3, 1, 1),
            (262, 3, 1, 1), (273, 4, 1, 8), (277, 3, 1, 1), (278, 4, 1, 256),
            (279, 4, 1, 65536), (284, 3, 1, 1))
    tiff = (b"II*\0" + struct.pack("<I", offset) + b"#" * 65536 + struct.pack("<H", len(tags))
            + b"".join(struct.pack("<HHII", *entry) for entry in tags) + bytes(4))
    yield "tiff", tiff, offset, b"\xff\xff"


def metadata(path):
    stat = path.stat()
    return stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns


def private_environment(root, args, stack):
    # UNIX socket names include XDG_RUNTIME_DIR. Keep them short on any
    # checkout while retaining logs and actual cache files under --output.
    short = Path(stack.enter_context(tempfile.TemporaryDirectory(dir="/tmp", prefix="gb-source-")))
    linked = short / "out"
    linked.symlink_to(root.parent, target_is_directory=True)
    env = private_session(linked / root.name, args.render_node, stack, args.labwc)
    for key in ("GAYBAR_CONTROL_SOCKET", "WAYLAND_DEBUG", "VK_LAYER_VALIDATE_SYNC",
                "GAYBAR_WALLPAPER_VALIDATION", "VK_LOADER_DEBUG"):
        env.pop(key, None)
    return env


def gate(root, phase, preload, stack, path=None):
    ready, release = root / "holding", root / "release"
    os.mkfifo(release, 0o600)
    descriptor = os.open(release, os.O_RDWR | os.O_CLOEXEC)
    stack.callback(os.close, descriptor)
    env = dict(GB_SOURCE_TEST_PHASE=phase, GB_SOURCE_TEST_READY=str(ready),
               GB_SOURCE_TEST_RELEASE=str(release), LD_PRELOAD=str(preload))
    if path:
        env["GB_SOURCE_TEST_PATH"] = str(path)
    return env, ready, descriptor


def framebuffer(env, grim):
    capture = subprocess.run([grim, "-o", "HEADLESS-1", "-"], env=env, check=True,
                             capture_output=True, timeout=6)
    with Image.open(BytesIO(capture.stdout)) as image:
        return tuple(image.getpixel((image.width // 2, image.height // 2))[:3])


@contextmanager
def running(binary, config, env, log):
    with log.open("wb") as stream:
        process = subprocess.Popen([binary, "run", config], env=env, stdout=stream,
                                   stderr=subprocess.STDOUT)
        try:
            yield
        finally:
            stop(process)


def wait_failure(log):
    wait(lambda: "[wallpaper] could not prepare" in log.read_text(errors="replace"), 15)


def closed_writer(root, source, damaged, args):
    red, blue = solid_png(RED), solid_png(BLUE)
    assert len(red) == len(blue)
    changed = bytearray(blue)
    if damaged:
        changed[len(changed) // 2] ^= 0xff
    source.write_bytes(red)
    with ExitStack() as stack:
        env = private_environment(root, args, stack)
        config = root / "wallpaper.kdl"
        config.write_text(kdl(playlist("*", [source])))
        writer = stack.enter_context(source.open("r+b", buffering=0))
        shared = stack.enter_context(mmap.mmap(writer.fileno(), 0))
        shared[:] = red
        active_log = root / "current.log"
        with running(args.binary, config, env, active_log):
            wait(lambda: framebuffer(env, args.grim) == RED, 15)
            wait(lambda: len(list((root / "cache").rglob("*.rgba"))) == 1)
            before = metadata(source)
            shared[:] = changed
            shared.flush()
            shared.close()
            os.fsync(writer.fileno())
            writer.close()
            after = metadata(source)
            subprocess.run([args.binary, "check", "--preflight", config], env=env, check=True,
                           stdout=subprocess.DEVNULL, timeout=15)
            subprocess.run([args.binary, "reload", "--wait"], env=env, check=True,
                           stdout=subprocess.DEVNULL, timeout=15)
            if damaged:
                wait_failure(active_log)
                assert framebuffer(env, args.grim) == RED
            else:
                wait(lambda: framebuffer(env, args.grim) == BLUE, 15)
        colors = []
        for label, cache in (("warm", root / "cache"), ("cold", root / "cold-cache")):
            cache.mkdir(exist_ok=True)
            log = root / f"{label}.log"
            with running(args.binary, config, env | {"XDG_CACHE_HOME": str(cache)}, log):
                if damaged:
                    wait_failure(log)
                    assert framebuffer(env, args.grim) != RED
                else:
                    wait(lambda: framebuffer(env, args.grim) == BLUE, 15)
                colors.append(framebuffer(env, args.grim))
        assert colors[0] == colors[1]
        return dict(metadata_collision=before == after, warm=colors[0], cold=colors[1])


def alias_boundary(root, source, data, offset, damage, args):
    root.mkdir()
    source.write_bytes(data)
    alias = source.with_name("second")
    os.link(source, alias)
    config = root / "aliases.kdl"
    config.write_text(kdl(playlist("*", [source, alias])))
    command = [args.binary, "check", "--preflight", config]
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL, timeout=15)
    with ExitStack() as stack:
        env, ready, release = gate(root, "alias", args.preload, stack, alias)
        writer = stack.enter_context(source.open("r+b", buffering=0))
        shared = stack.enter_context(mmap.mmap(writer.fileno(), 0))
        shared[:] = data
        with (root / "preflight.log").open("wb") as log:
            process = subprocess.Popen(command, env=os.environ | env, stdout=log, stderr=log)
            try:
                wait(ready.exists, 15)
                before = metadata(source)
                shared[offset:offset + len(damage)] = damage
                shared.flush()
                shared.close()
                os.fsync(writer.fileno())
                writer.close()
                after = metadata(source)
                os.write(release, b"1")
                status = process.wait(15)
            finally:
                os.write(release, b"x")
                stop(process)
        fresh = subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               timeout=15).returncode
        assert status != 0 and fresh != 0
        assert alias.read_bytes()[offset:offset + len(damage)] == damage
        return dict(metadata_collision=before == after, edit_offset=offset,
                    gated_status=status, fresh_status=fresh)


def decoder_boundary(root, phase, args):
    red, blue = solid_png(RED), solid_png(BLUE)
    with ExitStack() as stack:
        env = private_environment(root, args, stack)
        source = root / "image.png"
        source.write_bytes(red)
        config = root / "wallpaper.kdl"
        config.write_text(kdl(playlist("*", [source])))
        probe, ready, release = gate(root, phase, args.preload, stack)
        writer = stack.enter_context(source.open("r+b", buffering=0))
        shared = stack.enter_context(mmap.mmap(writer.fileno(), 0))
        shared[:] = red
        before = metadata(source)
        with running(args.binary, config, env | probe, root / "first.log"):
            try:
                wait(ready.exists, 15)
                shared[:] = blue
                after = metadata(source)
                os.write(release, b"1")
                expected = BLUE if phase == "capture" else RED
                wait(lambda: framebuffer(env, args.grim) == expected, 15)
            finally:
                os.write(release, b"x")
        for name, data, color in (("blue", blue, BLUE), ("red", red, RED), ("blue-again", blue, BLUE)):
            shared[:] = data
            with running(args.binary, config, env, root / f"{name}.log"):
                wait(lambda: framebuffer(env, args.grim) == color, 15)
        count = len(list((root / "cache").rglob("*.rgba")))
        assert count == 2
        return dict(metadata_collision=before == after, first=expected, entries=count)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path, help="new directory")
    parser.add_argument("--source-directory", type=Path, action="append",
                        help="test each supplied filesystem; default uses the output directory")
    parser.add_argument("--render-node", default="/dev/dri/renderD128")
    parser.add_argument("--labwc", default=shutil.which("labwc"))
    parser.add_argument("--grim", default=shutil.which("grim"))
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    if not args.labwc or not args.grim:
        parser.error("labwc and grim are required")
    args.binary, args.output = args.binary.absolute(), args.output.resolve()
    args.output.mkdir(parents=True)
    args.preload = args.output / "source_gate.so"
    subprocess.run([args.cc, "-std=c23", "-O2", "-shared", "-fPIC", "-pthread", "-ldl",
                    Path(__file__).with_name("source_gate.c"), "-o", args.preload], check=True)
    result = {}
    for index, directory in enumerate(args.source_directory or [args.output]):
        available = directory.resolve()
        for kind in ("valid", "corrupt"):
            name = f"{index}-{kind}"
            with tempfile.TemporaryDirectory(dir=available) as private:
                result[name] = closed_writer(args.output / name, Path(private) / "source.png",
                                             kind == "corrupt", args)
        for kind, data, offset, damage in alias_inputs():
            name = f"{index}-alias-{kind}"
            with tempfile.TemporaryDirectory(dir=available) as private:
                result[name] = alias_boundary(args.output / name, Path(private) / "first", data,
                                              offset, damage, args)
    for phase in ("capture", "decode"):
        result[phase] = decoder_boundary(args.output / phase, phase, args)
    (args.output / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"passed {len(result)} public source tests")


if __name__ == "__main__":
    main()
