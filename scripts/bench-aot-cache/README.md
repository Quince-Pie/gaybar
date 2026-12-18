# Provider cache admission checks

The private Wayland session starts a static software bar, then reloads two bundled Wasm providers. A FUSE server holds one lookup under the session’s XDG cache directory. A second Gaybar control client inspects status while that request remains outstanding. The compositor uses the headless backend and Pixman.

Build the fixtures with the project’s C23 compiler and libfuse 3 development headers. The session also needs Python 3, labwc, access to `/dev/fuse`, and an enabled unprivileged `fusermount3` helper.

```sh
repo=$(pwd)
checks="$repo/scripts/bench-aot-cache"
work=$(mktemp -d)
cc -std=c23 -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -I"$repo/src" -I"$repo/vendor" "$checks/ownership.c" -o "$work/ownership"
"$work/ownership"

cc -std=c23 -O2 -Wall -Wextra "$checks/gate.c" \
  $(pkg-config --cflags --libs fuse3) -o "$work/gate"
for scenario in admission native-cache shutdown long missing home foreign mode symlink collision; do
  python3 "$checks/session.py" --repo "$repo" --binary "$binary" \
    --server "$work/gate" --out "$work/$scenario" --case "$scenario" --expect responsive
done
```

Set `binary` to the packaged Gaybar executable. Each scenario writes its own result JSON and process logs. An older synchronous build can be checked with `--expect blocked`. The observation deadline defaults to 400 ms. `--delay` changes it.

The ordinary leaf case holds the kernel lookup for `gaybar/aot`. The native-cache case holds the XDG path’s symlink resolution before it reaches a backing filesystem supporting `O_TMPFILE`. It checks two persisted artifacts, removes both providers, verifies that the idle host owns one directory descriptor, and admits both providers again. Inotify records reads of both existing cache entries. Their inodes and SHA-256 digests must survive reuse. The high-level FUSE server exercises admission, error recovery, and descriptor lifetime on the other paths. It has no `O_TMPFILE` operation.

The remaining cases include a 5,000-byte path, missing directory components, the HOME fallback, a foreign UID, a nonprivate mode, a final symlink, a regular file occupying the expected name, and shutdown with a kernel lookup still outstanding. The negative cases repair the offending entry and require the next reload to succeed on the same host.

The C ownership fixture links the production scope state machine and its public deadline query to a controlled completion source. It checks both cancel-completion orders, owner and ticket identity, sharing between admissions, submitted-file ownership, allocation and submission failure, exact quota boundaries, directory metadata, and the deadlines after repeated cancellation admission pressure.

## Compiler artifact publication and eviction

Run from the repository development shell with an existing release archive. Each file under alternatives is a delta against the current production cache. The build uses the same artifact creation, verification, seal and mapping routines for all candidates.

```sh
export BUILD_DIR="$PWD/build/gcc-mold-release"
out=$(mktemp -d)
scripts/bench-aot-cache/run build "$out"
scripts/bench-aot-cache/run check "$out"
scripts/bench-aot-cache/run measure "$out" "$out/selection" 63148453 \
  --roots "$out/disk" /dev/shm/gaybar-aot-selection --cpus 6,8,10,12 \
  --variants baseline coarse threshold keyed direct direct-whole direct-guard direct-readers candidate --blocks 3 --reps 7 --small
scripts/bench-aot-cache/run measure "$out" "$out/fresh" 331020267 \
  --roots "$out/disk" /dev/shm/gaybar-aot-confirm --cpus 6,8,10,12 \
  --variants baseline direct-whole candidate --blocks 5 --reps 11
```

Choose four available physical cores and filesystems with the desired durability behavior. Each sample has two untimed warm-up operations. The matrix randomizes case, candidate and filesystem within each block, checks equal completed work and writes the raw samples to `samples.jsonl`. Durations include actual file and directory synchronization. A warm source is a newly empty destination memfd which the production verifier fills and seals. Rank scans use actual private directory entries with configurable sparse sizes and deterministic ages. Four-worker cases share the same inherited directory descriptor, start through pipes and run on separate cores. The reported per-cell values are median wall time, p99 wall time and median slowest publishing worker, in microseconds.

The historical implementation drops a newer publication when an older corrupt reader or an evictor resumes. The race control also checks independent directory descriptions after fork and preserved LRU peers. The lifetime control stops real cold publishers before and after the first link, tests warmed readers across replacement, interrupts a lock, checks symlinks and injects cleanup allocation failure. The arithmetic control substitutes three near-maximum regular-file metadata sizes to exercise the full off_t sum. The size-swap control pauses between observations of two valid keys while a writer increases the first file and then decreases the second. Their sizes always exceed the nominated cap. A size scan allowing both replacements incorrectly reports zero files removed.

The coarse contender holds the directory exclusively during publish and ranking. The keyed contender uses an inode lock plus identity revalidation for replacement. The threshold contender avoids ranking storage below quota while allowing replacements during its preliminary scan. The three direct variants attempt linking the anonymous file straight into a vacant name. Direct-whole holds exclusive access for its one ranking scan. Direct-guard holds exclusive access for a size pass and second ranking pass. Direct-readers allows simultaneous preliminary scans and excludes all publishers during them. Production allows create-only links and preliminary scans to overlap while replacements use exclusive ownership. Any preliminary overage triggers a new full scan under an exclusive lock. The wide counter retains the mathematical total even when eligible sparse files exceed UINT64_MAX.

With GCC 16.2 on Linux 7.3.1, 55 fresh samples per cell on tmpfs measured 24.64 → 13.65 µs median and 62.40 → 18.42 µs p99 for a 4 KiB publication followed by trimming 31 resident entries. Four concurrent instances measured 79.88 → 64.79 µs median. The complete 512-entry below-limit scan measured 297.84 → 146.40 µs. Three create-only writers alongside that scan measured 28.12 µs median maximum publishing time with production and 163.91 µs with direct-whole. A just-over-limit scan removing one of 512 measured 313.55 µs with production and 167.75 µs with direct-whole. Four deliberate same-key replacements measured 41.64 µs median with production, 27.69 µs with direct-whole and 26.03 µs with the historical unsynchronized implementation. On the measured ext4 NVMe mount, a 4 KiB cold publication took around 4.5 ms, dominated by synchronization. The below-limit 512-entry scan improved from 373.17 to 204.18 µs. These numbers characterize the nominated filesystems and workloads. Warm lookups use the same unlocked descriptor-copy and verification path.
