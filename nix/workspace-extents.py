"""Emit the nonzero 4 KiB extents of the immutable packaged guest disk."""

from pathlib import Path
import sys

BLOCK = 4096


def main(source):
    with source.open("rb") as disk:
        size = disk.seek(0, 2)
        if not 0 < size <= 2**63 - 1 or size % 512:
            raise ValueError("expected a nonempty, sector-aligned raw workspace disk")
        disk.seek(0)
        print(f"static const off_t packaged_size = {size};")
        print("static const struct extent packaged_data[] = {")
        offset, start = 0, None
        while chunk := disk.read(256 * 1024):
            for i in range(0, len(chunk), BLOCK):
                block = chunk[i : i + BLOCK]
                if block.count(0) != len(block):
                    if start is None:
                        start = offset
                elif start is not None:
                    print(f"    {{{start}, {offset}}},")
                    start = None
                offset += len(block)
        if offset != size:
            raise ValueError("disk size changed during packaging")
        if start is not None:
            print(f"    {{{start}, {size}}},")
        print(f"    {{{size}, {size}}}\n}};")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
