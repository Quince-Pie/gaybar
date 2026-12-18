# GSP renderer overlay qualification

Run this directory’s `run` script with a repository checkout and its matching release `libgaybar.a`. The script writes source variants and executables outside the checkout. The production target directly includes the checked-out renderer. Comparison patches replace only the admission representation in private copies of that renderer. The fixture supplies immutable synthetic base-image accessors. Every submitted packet passes the real GSP codec, renderer admission, revision/order checks, and retained asset getters.

The `check` mode exercises wire order and superseded malformed entries, text A→B→A revision semantics, component-wise BG/VISUAL/CLEAR folds, scroll replacement, input byte overwrite, dirty-node deduplication, four retained immutable snapshots, exact quota boundaries, mixed compact plus ranked snapshots, compact storage shared across older readers, zero-workspace replay, allocator fault injection, retry, release, and repeated-source animation.

The `timing` mode randomizes case/variant order within blocks and uses matched operation seeds. Each process warms up six transactions. Each measured operation includes structural and semantic validation, staging and publication, the specified number of active and retained asset lookups, release of the former root, and draining dirty text. It verifies the checksum of every sampled update across alternatives. Each CSV row gives median, p95 and p99 in microseconds for admission, paired lookups, and the full measured operation, followed by active and active-plus-held service-accounted KiB and process peak resident KiB. Linux CPU affinity requires a permitted logical CPU. Record the CPU, compiler, kernel, power policy and sibling load alongside the raw output. Use an idle machine and process-isolated selection and confirmation with distinct seeds. Archived getter runs that reused the early six control binaries inherited the Python parent’s high-water mark. Omit these RSS fields from comparison. Current executables read Linux VmHWM for their own process.

The `resource` mode builds allocation-instrumented versions. These disable timing, track requested byte counts for storage managed by the renderer translation unit, and leave the allocator’s own metadata and externally linked libraries outside that count. Each stderr sample reports the initial live requested bytes, largest simultaneous requested byte count and the number of successful allocation calls. Use the same explicit ten case arguments printed by the benchmark binary.

The synthetic measurements do not include scene-image construction, frame rasterization, compositor IPC, or users’ actual application frequencies. The application’s full renderer, GPU and Wayland tests cover the integrated paths. All runs use invocations embedded in the archived environment and cases metadata. Selection and confirmation results apply to the stated workload and machine.

## Reproduction

```sh
repo=/path/to/gaybar
lib=$repo/build/gcc-mold-release/libgaybar.a
q=/path/to/qualification
"$q/run" "$repo" "$lib" /tmp/gsp-check check
"$q/run" "$repo" "$lib" /tmp/gsp-choose timing --cpu 6 --blocks 3 --reps 39 --seed 384071 --variants master flat ranked small final final16 ordered ordered16 packed
"$q/run" "$repo" "$lib" /tmp/gsp-order timing --cpu 6 --blocks 3 --reps 31 --seed 519473 --variants final ordered hybrid hybrid16 domain16
"$q/run" "$repo" "$lib" /tmp/gsp-confirm timing --cpu 6 --blocks 7 --reps 97 --seed 718367 --variants master flat ranked final hybrid domain16 production
GSP_CONSUMER=paint "$q/run" "$repo" "$lib" /tmp/gsp-paint timing --cpu 6 --blocks 5 --reps 67 --seed 883157 --variants master ranked final hybrid production --limit tiny-one many-one mixed-random mixed-sorted sparse-one full-scan long-text
GSP_PAYLOAD_SWEEP=1 "$q/run" "$repo" "$lib" /tmp/gsp-width timing --cpu 6 --blocks 3 --reps 31 --seed 481093 --variants hybrid domain16 production
"$q/run" "$repo" "$lib" /tmp/gsp-resources resource
/tmp/gsp-resources/bins/production-resource 4096 1 1 256 3 90891 singletext 32 1 random
```

The `master` control reproduces the former scan-and-sort service. The `flat`, `binary`, `radix`, `ranked` and `small` controls share phase boundaries and differ in page versus flat storage, local search, and update ordering. `final` and `final16` apply explicit quota planning with 64 or 16 keys per page. `ordered` streams all monotone domains. `hybrid` keeps interleaved batches indexed when workspace permits. `domain16` uses 16-key text pages and 64-key visual and scroll pages. `packed` requests packed sorted domains throughout. `production` directly includes the current renderer and chooses the text page size on the first text-bearing patch. The choice is stable over this overlay’s lifetime. The first packet’s mean text size is a heuristic. Pinned-reader lifetime, payload changes after this first patch, and the machine’s cache geometry can change which fixed page width wins.

For the final matched frame-item confirmation, the table shows median and p99 microseconds for validation, publication, paint lookups and release together. Five new blocks yielded 335 samples per cell. The 13-case getter confirmation used seven blocks and 679 samples per cell. Checked outputs matched for all samples. Measurements used Linux 7.3.1, GCC 16.2.0 with `-O3`, an AMD Ryzen 9 9950X3D and a pinned performance-governor CPU 6 with its SMT sibling idle.

| Frame workload | Previous p50 / p99 µs | Delivered p50 / p99 µs |
| --- | ---: | ---: |
| 8 nodes, one update | 0.471 / 1.019 | 0.320 / 0.474 |
| 4,096 nodes × 256-byte text, one update | 279.063 / 302.105 | 1.934 / 2.225 |
| 1,024 nodes × 2,048-byte text, one update | 97.804 / 113.365 | 2.003 / 4.525 |
| 768 nodes spaced 131 apart, one update | 48.340 / 57.406 | 6.833 / 9.173 |
| 1,024 nodes, 128 sorted mixed writes | 88.505 / 99.525 | 18.565 / 23.270 |
| 1,024 nodes, 128 random mixed writes | 116.919 / 126.813 | 31.018 / 65.420 |
| 2,048 nodes, one write and every paint item in both versions | 448.050 / 476.927 | 37.230 / 44.014 |

Allocation counts include required and optional successful allocations in the service translation unit. The table reports the median of three requests following six warmups. Each entry gives peak live requested bytes above the pre-operation allocation total, followed by allocation calls. Total process memory also includes the input packet, image object and fields supplied by the fixture, rendering dependencies, allocator metadata and other runtime storage. Process RSS is recorded separately.

| Workload | Previous peak B / calls | Ranked control peak B / calls | Delivered peak B / calls |
| --- | ---: | ---: | ---: |
| 4,096 × 256 B | 6,291,648 / 10 | 25,272 / 7 | 21,144 / 3 |
| 1,024 × 2,048 B | 3,408,064 / 10 | 138,808 / 7 | 34,840 / 3 |
| 768 sparse rows | 1,081,536 / 10 | 18,856 / 7 | 12,624 / 3 |
| 1,024 rows, 128 mixed updates | 1,468,336 / 12 | 329,792 / 94 | 282,616 / 48 |

## Ownership and resource bounds

Dense key prefixes use direct indexing into a packed directory. Sparse prefixes use binary search, followed by an occupancy-bit rank to locate the live row. A changed page is built once from its exact admitted row and payload sizes. Reused pages keep their own references. A retained paint root keeps its old text, revision, color, visual and scroll coordinates. Packed domains borrow the original allocation directly. The public root and backing bytes have separate reference counts, so new versions do not build a chain of logical roots. Under a tight scene budget, the planner checks at most eight ways to retain the available packed origins, and chooses packed or ranked storage in each remaining domain using the actual bytes reclaimed at publication. It also tries an exact-size dirty array when geometric growth would exhaust scene credit.

The planner makes a sizing pass before allocating any candidate pages. It reuses complete unchanged pages without reading their row payloads. The regular path skips unchanged domains. A 32-entry stack index handles small batches. The optional larger index and ordering scratch together stay inside the unused workspace quota. Repeated input does not require a proportional heap allocation at zero workspace. A forward-ordered domain streams the immutable packet directly. Unordered input with insufficient index storage replays the packet by occupied ordinal range, which can require work proportional to packet length times the number of touched ranges. This preserves arbitrary wire order, duplicate semantics, and the full supported key space. One bounded 64-row stack buffer holds each merged page.

The scene budget accounts the set of published, reachable objects, including pinned old generations. During a successful transaction the previous and successor states coexist before publication. The old reachable set and the newly admitted set bound this overlap. Add the capped working storage, stack and allocator overhead for a transient process bound. The caller owns the input wire bytes for the call. VmHWM separately measures the process high-water mark. An allocation failure during mandatory staging leaves the incumbent root and revision intact. Optional sorting allocations can fail over to in-place ordering or range replay.

Bitmap rank and persistent structural sharing are documented in the CHAMP paper. Linux XArray is a separate production sparse radix-directory reference. The portable controls measure how those mechanisms interact with this renderer’s immutable paint readers and mutable packet order. [CHAMP paper](https://ir.cwi.nl/pub/24029/24029B.pdf) [Linux XArray](https://docs.kernel.org/core-api/xarray.html)

## GSP2 visual style ownership

`style-copy.py` compares transfers of a full 544-byte `gb_visual_style` from potentially unaligned GSP2 bytes into an aligned immutable render asset. The workload starts with full styles on every populated node and sends exclusively visual updates. Every sample includes protocol validation, immutable patch admission, both current and pinned-prior paint-item lookups, and reference release. Each contender must match the retained memory accounting and consumer checksum for the same seed. All scalar members occupy complete naturally aligned 1-, 4- or 8-byte fields. The aligned storage preserves the complete object representation, including inactive bytes. [WG14 issue 219](https://www.open-std.org/jtc1/sc22/WG14/issues/c99/issue0219.html)

```
python3 scripts/bench-render-patches/style-copy.py "$repo" "$lib" /tmp/style-selection \
  --compiler gcc=gcc --compiler clang=clang --cpu 6 --seed 691891 \
  --blocks 4 --reps 67 --variants whole word pair lane line
python3 scripts/bench-render-patches/style-copy.py "$repo" "$lib" /tmp/style-confirm \
  --compiler gcc=gcc --compiler clang=clang --cpu 6 --seed 5428781 \
  --blocks 7 --reps 97 --variants whole production
```

On the x86-64 reference host, fresh confirmation with GCC 16.2 measured median complete-operation times of 1.143 to 1.032 µs for a point update in 256 densely styled nodes, 18.265 to 16.701 µs for 32 scattered updates in 1,024, and 28.503 to 27.211 µs for 256 sorted updates. Clang 22.1.8 measured 0.982 to 0.951 µs, 15.159 to 14.557 µs, and 19.917 to 19.667 µs for those cases. The one-node case measured 0.20 µs with GCC and 0.19 µs with Clang for both mechanisms. Three large sections lost to the original whole-object transfer with GCC, where 32 scattered updates measured 28.228 µs versus 18.525 µs in a separate confirmation.
