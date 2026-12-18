# Wallpaper source qualification

Use a new output directory for each run. The tests copy or generate every fixture before making hard links, editing mappings or requesting page-cache eviction. The public checks require the installed Gaybar binary, Labwc with a DRM render device, grim, Python with Pillow and NumPy, and a C compiler.

```sh
q=scripts/bench-wallpaper
python3 "$q/source_content.py" --binary "$package/bin/gaybar" --output "$out/sources" \
  --source-directory "$out" --source-directory /dev/shm
python3 "$q/header_proof.py" --repo . --output "$out/header-table"
```

The public test checks complete same-inode, same-size PNG replacements across reloads and clean or resident decoded caches. It changes three real header formats between explicit hard-link admissions. The JPEG changes after 8 KiB and the TIFF after 64 KiB. Two separately gated epochs check an edit preceding capture and an edit after capture but before libvips receives the descriptor. The returned JSON records whether each kernel and filesystem retained the timestamp tuple across the edit.

The header controls build complete native workers in the wallpaper development environment. Supply the package's precompiled shader directory. Use a small PNG, a larger PNG, a photo and a seekable TIFF. The harness also generates a JPEG with a long comment before its dimensions. Optional additional images, such as an AVIF and PDF, participate in the mixed corpus.

```sh
python3 "$q/playlist_controls.py" --repo . --shaders "$shaders" \
  --output "$out/header-workers" --variants 0 whole prefix select
for trial in select confirm; do
  repeats=7
  if [ "$trial" = confirm ]; then repeats=9; fi
  python3 "$q/header_modes.py" --workers "$out/header-workers" --stage "$trial" \
    --output "$out/headers-$trial" --repeat "$repeats" --rows 256 --cpu "$cpu" \
    --tiny "$q/fixtures/a.png" --png "$png" --jpeg "$jpeg" --tiff "$tiff" --extra "$pdf" "$avif"
done
```

Each repetition starts a complete worker through its normal sealed-plan verification entry point. The controls compare fresh descriptor probes, complete small-file observations, guarded native PNG/JPEG prefix observations, and their combination. Directory entries, repeated explicit names and mixed input are exercised separately. The first randomized round warms process code and filesystem pages. The two stages use independent orderings.

For native encoded-byte costs, build with the same BLAKE3 and OpenSSL versions as the software under examination. The command reports raw digests so they can be compared directly against independent tools. The production identity reserves a separate one-byte domain for ordinary input. The timing includes allocation, filling, sealing, teardown and a complete consumer reread where requested by the selected method. Equality comparison retains a full source-sized reference block between invocations. The output also records wall, thread and process CPU time, encoded size and source-page residency before timing.

```sh
cc -std=c23 -O3 "$q/source_identity.c" $(pkg-config --cflags --libs libblake3 libcrypto) \
  -o "$out/source-id"
for trial in select confirm; do
  for family in identity capture; do
    python3 "$q/source_cost.py" --native "$out/source-id" --stage "$trial" \
      --family "$family" --cpu "$cpu" --input "$png" "$jpeg" "$tiff" \
      --output "$out/$family-$trial"
  done
done
```

To reproduce the optional task-parallel comparison, link the benchmark with a BLAKE3 build exporting `blake3_hasher_update_tbb` and define `BLAKE3_USE_TBB`. Use `--family threads --cpu 12 8-11 8-15` or corresponding independent CPU sets. The delivered shared content service uses the SIMD-dispatched single-thread BLAKE3 implementation.

Run the backing-store controls in a disposable x86 Linux guest. The command requires static x86_64 BusyBox, a static-capable C23 compiler with Linux UAPI, the BLAKE3 source distribution, cpio, e2fsprogs, btrfs-progs, kmod and QEMU. Use a kernel built with ext4 and Btrfs fs-verity. All image formatting and the intentionally full volume are confined to newly created files under the supplied output directory.

```sh
python3 "$q/source_kernel.py" --repo . --output "$out/source-kernel" \
  --kernel "$bzimage" --modules "$module_tree" --release "$kernel_release" \
  --busybox "$static_busybox" --cc "$musl_cc" --blake-c "$blake_source/c"
```

The guest verifies that the measured fs-verity identifier is immutable and distinct from its ordinary-file identity, captures remain independent of subsequent writes, short file limits and a mid-stream I/O failure leave the output identity and descriptor count intact, and the identifier of an accepted snapshot matches its actual decoder bytes despite a mid-stream mapped write. Its source is on tmpfs, its preferred temporary disk and /tmp are full ext4, and /var/tmp is writable Btrfs. It requires an unlinked Btrfs result after that fallback. [Linux fs-verity](https://docs.kernel.org/6.18/filesystems/fsverity.html) [Linux file clone](https://man7.org/linux/man-pages/man2/FICLONERANGE.2const.html) [libvips source implementation](https://github.com/libvips/libvips/blob/v8.18.7/libvips/iofuncs/source.c)
