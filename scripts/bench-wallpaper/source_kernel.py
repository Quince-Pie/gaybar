#!/usr/bin/env python3
"""Run source-identity, immutable capture and full-volume controls in a private x86 Linux guest."""

import argparse
import lzma
import os
from pathlib import Path
import shutil
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, default=Path.cwd())
    p.add_argument("--output", type=Path, required=True, help="new directory for private images")
    p.add_argument("--kernel", type=Path, required=True, help="x86_64 bzImage")
    p.add_argument("--modules", type=Path, required=True, help="module tree containing lib/modules")
    p.add_argument("--release", required=True)
    p.add_argument("--busybox", type=Path, required=True, help="static x86_64 busybox")
    p.add_argument("--cc", required=True, help="static-capable x86_64 Linux C23 compiler")
    p.add_argument("--blake-c", type=Path, required=True, help="pinned BLAKE3 c/ source")
    p.add_argument("--seed-clone", type=Path, help="static workspace disk copy qualification executable")
    p.add_argument("--mkfs-btrfs", default="mkfs.btrfs")
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    args = p.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True)
    initrd = root / "initrd"
    for name in ("bin", "dev", "proc", "sys", "ram", "disk", "cow", "modules", "tmp", "var/tmp"):
        (initrd / name).mkdir(parents=True)
    here = Path(__file__).resolve().parent
    includes = args.repo.resolve() / "src"
    implementation = args.blake_c.resolve()
    blake = [implementation / name for name in
             ("blake3.c", "blake3_dispatch.c", "blake3_portable.c",
              "blake3_sse2_x86-64_unix.S", "blake3_sse41_x86-64_unix.S",
              "blake3_avx2_x86-64_unix.S", "blake3_avx512_x86-64_unix.S")]
    for name in ("generations", "storage", "storage_fault"):
        sources = [] if name == "generations" else [includes / "source/content.c", *blake]
        flags = ["-Wl,--wrap=pread"] if name == "storage_fault" else []
        subprocess.run([args.cc, "-static", "-O2", "-std=c23", "-D_GNU_SOURCE",
                        "-I", includes, "-I", implementation, here / f"source_{name}.c",
                        *sources, *flags, "-o", initrd / "bin" / name], check=True)
    if args.seed_clone:
        shutil.copy2(args.seed_clone, initrd / "bin/seed-clone")
    shutil.copy2(args.busybox, initrd / "bin/busybox")
    (initrd / "bin/sh").symlink_to("busybox")
    commands = []
    for module in ("virtio_pci", "virtio_blk", "crc32c_cryptoapi", "ext4", "btrfs"):
        output = subprocess.check_output(["modprobe", "-d", args.modules, "-S", args.release,
                                          "--show-depends", module], text=True)
        for line in output.splitlines():
            if not line.startswith("insmod "):
                continue
            path = Path(line.split()[1])
            target = initrd / "modules" / path.name.removesuffix(".xz")
            if target.exists():
                continue
            if path.suffix == ".xz":
                with lzma.open(path, "rb") as source, target.open("wb") as destination:
                    shutil.copyfileobj(source, destination)
            else:
                shutil.copy2(path, target)
            commands.append(f"bb insmod /modules/{target.name}")
    script = """#!/bin/sh
set -eu
bb() { /bin/busybox "$@"; }
bb mount -t devtmpfs devtmpfs /dev
bb mount -t sysfs sysfs /sys
bb mount -t proc proc /proc
bb mount -t tmpfs tmpfs /ram
""" + "\n".join(commands) + """
bb mount -t ext4 /dev/vda /disk
bb mount -t btrfs /dev/vdb /cow
bb uname -a
/bin/generations
/bin/storage /ram /disk /cow
""" + ("bb mkdir /cow/workspace-disk\n/bin/seed-clone /cow/workspace-disk\n"
       if args.seed_clone else "") + """bb mount --bind /disk /tmp
bb mount --bind /cow /var/tmp
bb dd if=/dev/zero of=/disk/fill bs=1M 2>/dev/null || :
bb sync
bb df -k /disk /cow
TMPDIR=/disk /bin/storage_fault /ram/fault-source /ram /cow
echo SOURCE_KERNEL_DONE
bb poweroff -f
"""
    init = initrd / "init"
    init.write_text(script)
    init.chmod(0o755)
    listing = b"\0".join(os.fsencode(path.relative_to(initrd)) for path in initrd.rglob("*")) + b"\0"
    with (root / "root.cpio").open("wb") as out:
        subprocess.run(["cpio", "-o", "--null", "--format=newc"], cwd=initrd,
                       input=listing, stdout=out, check=True)
    disk, cow = root / "ext4.img", root / "btrfs.img"
    for name, size in ((disk, 48), (cow, 160)):
        with name.open("xb") as content:
            content.truncate(size << 20)
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-O", "verity", disk],
                   check=True)
    subprocess.run([args.mkfs_btrfs, "-q", "-f", cow], check=True)
    cmd = [args.qemu, "-machine", "q35", "-accel", args.accel, "-m", "640M", "-smp", "2",
           "-cpu", "host" if args.accel == "kvm" else "max", "-kernel", args.kernel,
           "-initrd", root / "root.cpio", "-drive", f"file={disk},format=raw,if=virtio",
           "-drive", f"file={cow},format=raw,if=virtio", "-append", "console=ttyS0 loglevel=3 panic=-1",
           "-nographic", "-no-reboot"]
    log = root / "guest.log"
    with log.open("wb") as stream:
        subprocess.run(cmd, stdout=stream, stderr=subprocess.STDOUT,
                       timeout=80 if args.accel == "kvm" else 300, check=True)
    output = log.read_text()
    for token in ("SOURCE_KERNEL_DONE", "SOURCE_SNAPSHOT /disk backing=ef53",
                  "SOURCE_SNAPSHOT /cow backing=9123683e", "SOURCE_VERITY /disk identifier=1",
                  "SOURCE_VERITY /cow identifier=1", "alternate_fs=9123683e"):
        if token not in output:
            raise RuntimeError(f"missing {token!r} in {log}")
    if args.seed_clone and "SEED_CLONE_OK" not in output:
        raise RuntimeError(f"workspace disk clone verification failed in {log}")
    print(f"passed, guest transcript in {log}")


if __name__ == "__main__":
    main()
