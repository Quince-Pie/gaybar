"""Check distinct source and target authority directly at the packaged file-preparer boundary."""

import argparse
from array import array
from contextlib import contextmanager
import errno
import fcntl
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile

HEADER = struct.Struct("<IHHIiQQ")
EPOCH = 17
FILE = 11
INIT, READY, INVOKE, RESULT, STOP, RESOURCE = range(1, 7)
SEED = 0x31445347


def frame(kind, length, seq):
    return HEADER.pack(0x34574247, 4, kind, length, 0, EPOCH, seq)


def receive(sock, length):
    data = bytearray()
    while len(data) < length:
        piece = sock.recv(length - len(data))
        if not piece:
            raise EOFError
        data.extend(piece)
    return bytes(data)


def response(sock, seq):
    magic, version, op, length, status, epoch, sequence = HEADER.unpack(
        receive(sock, HEADER.size)
    )
    assert (magic, version, epoch, sequence, status) == (0x34574247, 4, EPOCH, seq, 0)
    return op, receive(sock, length)


@contextmanager
def worker(binary, destination, returncode=0):
    control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    control.settimeout(5)
    with control, child:
        sock_copy = fcntl.fcntl(child, fcntl.F_DUPFD_CLOEXEC, 10)
        target_copy = -1
        try:
            actions = [(os.POSIX_SPAWN_DUP2, sock_copy, 3)]
            if destination is not None:
                target_copy = fcntl.fcntl(destination, fcntl.F_DUPFD_CLOEXEC, 10)
                actions.append((os.POSIX_SPAWN_DUP2, target_copy, 4))
            actions.append((os.POSIX_SPAWN_CLOSEFROM, 4 if destination is None else 5))
            pid = os.posix_spawn(
                binary, [binary, str(os.getpid())], {}, file_actions=actions
            )
        finally:
            os.close(sock_copy)
            if target_copy >= 0:
                os.close(target_copy)
        child.close()
        try:
            limits = struct.pack("<QIIIIQ", 0, 8192, 48, 0, FILE, 1 << 30)
            control.sendall(frame(INIT, len(limits), 0) + limits)
            assert response(control, 0) == (READY, b"")
            yield control
        finally:
            control.close()
            _, status = os.waitpid(pid, 0)
            if sys.exception() is not None:
                pass
            elif os.WIFEXITED(status):
                assert os.WEXITSTATUS(status) == returncode, status
            else:
                raise RuntimeError(f"unexpected worker wait status {status}")


def seed(source, target):
    return struct.pack("<III", SEED, len(source), len(target)) + source + target


def send(sock, kind, seq, data, descriptor=None):
    packet = frame(kind, len(data), seq)
    if descriptor is None:
        sock.sendall(packet + data)
        return
    rights = [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array("i", [descriptor]))]
    count = sock.sendmsg([packet], rights)
    sock.sendall(packet[count:] + data)


def reply(sock, sequence):
    op, data = response(sock, sequence)
    assert op == RESULT
    size, error, source = struct.unpack("<IiI", data)
    assert size == 8 and source in (0, 1)
    return error, bool(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, help="gaybar-prepare")
    args = parser.parse_args()
    binary = str(args.binary.resolve(strict=True))
    with tempfile.TemporaryDirectory() as tmp:
        source, target = Path(tmp, "source"), Path(tmp, "target")
        source.mkdir()
        target.mkdir()
        contents = bytes(4096) + b"disk" + bytes(508)
        (source / "seed").write_bytes(contents)
        src, dst = (os.open(p, os.O_RDONLY | os.O_DIRECTORY) for p in (source, target))
        try:
            with worker(binary, dst) as sock:
                send(sock, RESOURCE, 1, seed(b"se\x00ed\x00", b"bad\x00"), src)
                assert reply(sock, 1) == (-errno.EPROTO, False)
                send(sock, RESOURCE, 2, seed(b"absent\x00", b"bad\x00"), src)
                assert reply(sock, 2) == (-errno.ENOENT, True)
                send(sock, RESOURCE, 3, seed(b"seed\x00", b"disk\x00"), src)
                assert reply(sock, 3) == (0, False)
                assert (target / "disk").read_bytes() == contents
                assert not (source / "disk").exists() and not (target / "bad").exists()
                send(sock, STOP, 4, b"")
            with worker(binary, None) as sock:
                absolute = target / "absolute"
                send(
                    sock,
                    RESOURCE,
                    1,
                    seed(b"seed\x00", os.fsencode(absolute) + b"\x00"),
                    src,
                )
                assert (
                    reply(sock, 1) == (0, False) and absolute.read_bytes() == contents
                )
                send(sock, RESOURCE, 2, seed(b"seed\x00", b"missing-root\x00"), src)
                answer = reply(sock, 2)
                # Without FD 4 at bootstrap, the kernel may use that number for the
                # *subsequently received* source descriptor. It grants no target root.
                ok = answer in ((-errno.EBADF, False), (-errno.EPROTO, False))
                assert ok and not (source / "missing-root").exists(), (
                    answer,
                    list(source.iterdir()),
                )
                with (source / "seed").open("rb") as regular:
                    request = struct.pack("<IIQ", 0x31525347, 2, len(contents))
                    send(sock, RESOURCE, 3, request, regular.fileno())
                    op, data = response(sock, 3)
                    size, error, reserved_size, digest = struct.unpack("<IiQ32s", data)
                    assert (op, size, error, reserved_size, digest) == (
                        RESULT,
                        44,
                        -errno.EBADF,
                        0,
                        bytes(32),
                    )
                    identify = struct.pack("<IIQ", 0x31525347, 0, len(contents))
                    send(sock, RESOURCE, 4, identify, regular.fileno())
                    op, data = response(sock, 4)
                    size, error, byte_count, digest = struct.unpack("<IiQ32s", data)
                    assert (op, size, error, byte_count) == (
                        RESULT,
                        44,
                        0,
                        len(contents),
                    )
                    assert any(digest)
                send(sock, STOP, 5, b"")
            for kind in (INVOKE, RESOURCE):
                with worker(binary, dst, returncode=70) as sock:
                    # Neither an invocation nor a RESOURCE without SCM_RIGHTS grants a source.
                    send(sock, kind, 1, b"")
            print(
                "distinct and absent directory roots, malformed paths, recovery and missing descriptors passed"
            )
        finally:
            os.close(src)
            os.close(dst)


if __name__ == "__main__":
    main()
