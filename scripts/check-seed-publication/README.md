# Workspace disk and configuration publication

The CLI checks stop actual writers before writing a config or publishing a disk. They exercise normal creation, no-force reader visibility, writer death, I/O failure, maximum-length destination names, competing publishers and a failed workspace reset. The bundle and all destinations are private temporary files.

Run the checks from the repository root with a packaged Gaybar executable, a C23 compiler, Python 3.14. The provider checks also use labwc, libfuse 3, /dev/fuse and an enabled fusermount3 helper. Choose a short temporary path for the Wayland control socket.

```sh
work=$(mktemp -d)
binary=$(nix build --no-link --print-out-paths .#default)/bin/gaybar
cc -std=c23 -O2 -Wall -Wextra -shared -fPIC scripts/check-seed-publication/pause.c -o "$work/pause.so"
python3 scripts/check-seed-publication/cli.py "$binary" "$work/pause.so"
cc -std=c23 -O2 -Wall -Wextra scripts/bench-aot-cache/gate.c $(pkg-config --cflags --libs fuse3) -o "$work/gate"
for scenario in success parallel timeout shutdown helper-death origins source-read; do
    python3 scripts/check-seed-publication/provider.py "$binary" "$work/gate" "$work/$scenario" "$scenario"
done
```

The provider tests copy the packaged memory module into the test configuration directory. A private FUSE server pauses the actual READ of the seed. A separate client inspects the live bar while this request is held. The checks cover exact output bytes, independent grants, deadline expiry, cancellation, helper death and replacement, regular and symlink input authority, and distinct source and destination diagnostic spans. A FUSE server can retain outstanding kernel I/O after a fatal signal. Each test releases its deliberately held request and waits for process cleanup.

The file-preparer boundary checks cover separate directory capabilities, absent source or destination rights, absolute destinations and recovery after malformed paths. The ordinary model-binding suite submits sealed GBM2 files with byte budgets surrounding the entire 32-bit seed opcode, including its numerically equal low word in a 64-bit budget.

```sh
python3 scripts/check-seed-publication/roles.py "$(dirname "$binary")/../libexec/gaybar/gaybar-prepare"
```

### Sparse bytes, failures and concurrent input

The fault driver selects the non-cloning path, with real filesystem reads, writes, holes, leases and publication. Use a writable ordinary filesystem and tmpfs with Linux leases enabled. It checks partial I/O, EINTR, absent or inconsistent extent operations, EOF, zero writes, truncation, mapped changes, source vs destination error reporting and a nonblocking writer's lease break.

```sh
cc -std=c23 -D_GNU_SOURCE -O2 -Isrc -Wall -Wextra -shared -fPIC \
    scripts/check-seed-publication/sparse.c src/system/publication.c \
    -Wl,--wrap=ioctl,--wrap=lseek,--wrap=pread,--wrap=pwrite -o "$work/sparse.so"
python3 scripts/check-seed-publication/sparse.py "$work/sparse.so" /tmp /dev/shm
```

The `repeated_mutation` case keeps a writable mapping open and leaves mtime and ctime unchanged. On each pass, the writer transitions two pages through states 00, 10 and 11. Both reads see 01, a state the live file never had. If a filesystem cannot provide a private clone or a read lease, stop all writers while preparing the disk. A comparison catches the ordinary single mutation and punched-hole controls.

The real-clone fixture mutates the source immediately after the kernel accepts FICLONE. It validates the original bytes and sparse extent map with normal hole punching and with the first punch rejected. Run in a new private subdirectory of a writable Btrfs mount. The supplied directory will receive `src` and `winner`.

```sh
cc -std=c23 -D_GNU_SOURCE -O2 -Isrc -Wall -Wextra \
    scripts/check-seed-publication/clone.c src/system/publication.c \
    -Wl,--wrap=ioctl,--wrap=fallocate -o "$work/clone"
probe_dir=$(mktemp -d "$btrfs_mount/gaybar-seed.XXXXXXXX")
"$work/clone" "$probe_dir"
```

The existing source-identity guest also runs this test in its disposable Btrfs filesystem. Build the same executable with `-static` using a native x86-64 glibc toolchain with static libraries. Append `--seed-clone "$work/clone-static"` to the Linux 6.18 guest command. The guest checks the complete source bytes, a hole between the first two data pages, and at most 32 staged 512-byte sectors. [Guest parameters and source qualification](../bench-wallpaper/source-methods.md).
