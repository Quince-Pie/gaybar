"""Compare the native reader's data model with the KDL v2 official expected documents."""

import argparse
import math
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile


def document(driver: Path, source: Path) -> list | None:
    result = subprocess.run([driver, source], capture_output=True, text=True)
    if result.returncode == 1:
        return None
    result.check_returncode()
    roots = []
    stack = []
    for line in result.stdout.splitlines():
        event, name, annotation, kind, raw = line.split(":")
        name, annotation = bytes.fromhex(name), bytes.fromhex(annotation)
        if event == "0":
            node = (name, annotation, [], {}, [])
            (stack[-1][4] if stack else roots).append(node)
            stack.append(node)
        elif event == "4":
            stack.pop()
        else:
            match int(kind):
                case 0:
                    spelling = bytes.fromhex(raw).decode().replace("_", "")
                    value = int(spelling, 0)
                case 1:
                    value = bytes.fromhex(raw)
                case 2:
                    value = int.from_bytes(bytes.fromhex(raw), "big", signed=True)
                case 3:
                    (value,) = struct.unpack(">d", bytes.fromhex(raw))
                    if math.isnan(value):
                        value = "NaN"
                case 4:
                    value = ("boolean", bool(int(raw, 16)))
                case 9:
                    value = int(raw, 16)
                case 10:
                    value = None
                case _:
                    raise ValueError(f"unexpected value tag {kind}")
            if event == "1":
                stack[-1][2].append((annotation, value))
            elif event == "2":
                stack[-1][3][name] = annotation, value
            else:
                raise ValueError(f"unexpected event {event}")
    return roots


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path, help="kdl-org/kdl/tests/test_cases")
    corpus = parser.parse_args().corpus
    root = Path(__file__).resolve().parents[1]
    inputs = sorted((corpus / "input").glob("*.kdl"))
    if not inputs:
        parser.error("no KDL fixtures found")
    with tempfile.TemporaryDirectory() as tmp:
        driver = Path(tmp) / "kdl-events"
        subprocess.run(
            [
                *shlex.split(os.environ.get("CC", "cc")),
                "-std=c23",
                "-D_GNU_SOURCE",
                "-O2",
                "-Isrc",
                "-isystem",
                "vendor",
                "src/config/kdl_reader.c",
                "tests/helpers/kdl_events.c",
                "-o",
                driver,
            ],
            cwd=root,
            check=True,
        )
        valid = invalid = 0
        for source in inputs:
            value = document(driver, source)
            if source.stem.endswith("_fail"):
                if value is not None:
                    raise SystemExit(f"{source.name} should have been rejected")
                invalid += 1
            else:
                expected = document(driver, corpus / "expected_kdl" / source.name)
                if value is None or value != expected:
                    raise SystemExit(
                        f"{source.name} differs\nactual {value!r}\nexpected {expected!r}"
                    )
                valid += 1
        print(
            f"Matched {valid} expected documents and rejected {invalid} invalid documents."
        )


if __name__ == "__main__":
    main()
