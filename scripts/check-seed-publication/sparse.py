"""Exercise seed copy failure ownership, checked off-line input, and Linux read leases."""

import argparse
import ctypes
import errno
import fcntl
import mmap
import os
from pathlib import Path
import tempfile


def check_volume(volume, stage):
    names = (
        "real",
        "short_eintr",
        "no_extents",
        "data_only",
        "hole_error",
        "zero_read",
        "zero_write",
        "shrink",
        "mutation",
        "invalid_hole",
        "punch_after_read",
        "repeated_mutation",
        "read_lease",
        "lease_break",
    )
    size = 524288 + 512
    original = bytearray(size)
    for at in (0, 4100, 262143, 262144, 393231, size - 1):
        original[at] = 61
    with tempfile.TemporaryDirectory(dir=volume) as work:
        source, target = Path(work, "source"), Path(work, "staged")
        for mode, name in enumerate(names):
            source.write_bytes(original)
            target.unlink(missing_ok=True)
            with source.open("rb", buffering=0) as stream:
                src = stream.fileno()
                writer = (
                    -1
                    if name in ("read_lease", "lease_break")
                    else os.open(source, os.O_RDWR)
                )
                directory = os.open(work, os.O_DIRECTORY | os.O_RDONLY)
                mapping = None
                try:
                    address = None
                    if name in ("mutation", "punch_after_read", "repeated_mutation"):
                        mapping = mmap.mmap(writer, size, access=mmap.ACCESS_WRITE)
                        if name != "punch_after_read":
                            mapping[0] = mapping[262144] = 0
                        address = ctypes.addressof(ctypes.c_ubyte.from_buffer(mapping))
                    origin = ctypes.c_bool(True)
                    before = os.fstat(src)
                    result = stage(
                        src,
                        writer,
                        directory,
                        mode,
                        address,
                        ctypes.byref(origin),
                        os.fsencode(source),
                    )
                    after = os.fstat(src)
                    if name in (
                        "real",
                        "short_eintr",
                        "no_extents",
                        "data_only",
                        "read_lease",
                    ):
                        assert result == 0 and not origin.value, (name, result)
                        assert target.read_bytes() == original
                        assert 0 < target.stat().st_blocks * 512 <= 6 * 4096
                    elif name == "repeated_mutation":
                        # Each pass observes A=0 then B=1, but the hooked writer transitions
                        # through (A,B) values (0,0), (1,0), (1,1) and back via (1,0).
                        assert result == 0 and not origin.value
                        mixed = target.read_bytes()
                        assert (mixed[0], mixed[262144]) == (0, 1)
                    else:
                        expected = {-errno.ESTALE}
                        if name in ("hole_error", "zero_read", "zero_write"):
                            expected = {-errno.EIO}
                        elif name == "shrink":
                            expected.add(-errno.EIO)
                        assert result in expected and not target.exists(), (
                            name,
                            result,
                        )
                        assert origin.value == (name != "zero_write"), (
                            name,
                            origin.value,
                        )
                    if name in ("mutation", "repeated_mutation"):
                        assert before.st_mtime_ns == after.st_mtime_ns
                        assert before.st_ctime_ns == after.st_ctime_ns
                    if name in ("read_lease", "lease_break"):
                        assert fcntl.fcntl(src, fcntl.F_GETLEASE) == fcntl.F_UNLCK
                    print(volume, name, result, "source_origin", origin.value)
                finally:
                    if mapping is not None:
                        mapping.close()
                    if writer >= 0:
                        os.close(writer)
                    os.close(directory)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("library", type=Path)
    p.add_argument(
        "volume",
        type=Path,
        nargs="+",
        help="writable filesystem supporting read leases",
    )
    args = p.parse_args()
    library = ctypes.CDLL(args.library.resolve())
    stage = library.stage
    stage.argtypes = [
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_bool),
        ctypes.c_char_p,
    ]
    for volume in args.volume:
        check_volume(volume, stage)


if __name__ == "__main__":
    main()
