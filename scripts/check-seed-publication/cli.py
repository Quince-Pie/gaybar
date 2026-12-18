"""Run normal gaybar init with controlled failure and publication order in a throwaway directory."""

import argparse
import contextlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import select


def run(exe, *argv):
    return subprocess.run([exe, "init", *argv], capture_output=True, timeout=10)


@contextlib.contextmanager
def pause(exe, root, preload, boundary, argv, *, io_error=False):
    entered, enter_writer = os.pipe()
    continue_reader, release = os.pipe()
    env = os.environ | {
        "LD_PRELOAD": str(preload),
        "GB_PROOF_BOUNDARY": boundary,
        "GB_PROOF_ENTER": str(enter_writer),
        "GB_PROOF_RELEASE": str(continue_reader),
        "GB_PROOF_DIRECTORY": str(root),
    }
    if io_error:
        env["GB_PROOF_EIO"] = "1"
    child = subprocess.Popen(
        [exe, "init", *argv],
        pass_fds=(enter_writer, continue_reader),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    os.close(enter_writer)
    os.close(continue_reader)
    try:
        if not select.select([entered], [], [], 10)[0] or os.read(entered, 1) != b"\0":
            raise RuntimeError(f"missing {boundary} gate: {child.poll()}")
        yield child, lambda: os.write(release, b"1")
    finally:
        os.close(entered)
        os.close(release)
        if child.poll() is None:
            child.kill()
        child.wait(timeout=5)
        child.stdout.close()
        child.stderr.close()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("gaybar", type=Path)
    p.add_argument("preload", type=Path)
    p.add_argument("--historical", action="store_true")
    args = p.parse_args()
    fixed = not args.historical
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        bundle = root / "bundle"
        bundle.mkdir()
        exe = bundle / "gaybar"
        shutil.copy2(args.gaybar.resolve(strict=True), exe)
        (bundle / "workspace").mkdir()
        (bundle / "workspace/workspace.ext4").write_bytes(
            b"fixed-seed" + bytes(5120 - 10)
        )
        minimal = run(exe, "-t", "minimal", "--print")
        assert minimal.returncode == 0
        cfg = root / "config.kdl"
        for terminate, io_error in ((False, False), (False, True), (True, False)):
            if cfg.exists():
                cfg.unlink()
            with pause(
                exe,
                root,
                args.preload,
                "bytes",
                ["-t", "minimal", cfg],
                io_error=io_error,
            ) as (proc, resume):
                visible = cfg.read_bytes() if cfg.exists() else None
                assert visible == (None if fixed else b""), visible
                if terminate:
                    proc.kill()
                else:
                    resume()
                out, err = proc.communicate(timeout=10)
            expected = (
                None
                if (io_error or terminate and fixed)
                else (b"" if terminate else minimal.stdout)
            )
            actual = cfg.read_bytes() if cfg.exists() else None
            assert actual == expected, (actual, expected, err)
            print(
                f"no-force terminate={terminate} io_error={io_error}: before={visible!r}, final={None if actual is None else len(actual)}"
            )
        cfg.write_text("old working configuration")
        with pause(
            exe,
            root,
            args.preload,
            "bytes",
            ["--force", "-t", "minimal", cfg],
            io_error=True,
        ) as (proc, resume):
            assert cfg.read_text() == "old working configuration"
            resume()
            _, err = proc.communicate(timeout=10)
            assert proc.returncode
        assert (
            cfg.read_text() == "old working configuration"
            and list(root.glob(".config.kdl.tmp.*")) == []
        )
        name = root / ("a" * os.pathconf(root, "PC_NAME_MAX"))
        assert run(exe, "-t", "minimal", name).returncode == 0
        result = run(exe, "--force", "-t", "minimal", name)
        assert (result.returncode == 0) == fixed, result.stderr
        print("NAME_MAX force", result.returncode)
        data = root / "job"
        data.mkdir()
        guest = data / "guest"
        guest.mkdir()
        target = data / "config.kdl"
        with pause(exe, root, args.preload, "disk", ["-t", "workspace", target]) as (
            proc,
            resume,
        ):
            (guest / "workspace.ext4").mkdir()
            resume()
            _, err = proc.communicate(timeout=10)
            assert (proc.returncode != 0) == fixed, err
        print("nonregular concurrent disk winner", proc.returncode)
        bad = root / "bad"
        bad.mkdir()
        cfg = bad / "config.kdl"
        cfg.write_text("old working configuration")
        (bad / "guest").write_text("regular fixture")
        res = run(exe, "--force", "--reset-disk", "-t", "workspace", cfg)
        assert res.returncode
        retained = cfg.read_text() == "old working configuration"
        assert retained == fixed, (retained, res.stderr)
        print("failed workspace reset kept prior configuration", retained)


if __name__ == "__main__":
    main()
