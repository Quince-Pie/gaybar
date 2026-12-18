# Follower representation qualification

Run from the Gaybar checkout in its GCC development shell with a current native
`libgaybar.a`. Keep builds, sanitizers and other benchmarks outside the timing
window. Reserve a logical CPU and its SMT sibling. The runner pins the parent and
its children to the requested logical CPU. Rotate through the contenders before collecting a fresh confirmation separately.

```sh
scripts/bench-followers/build.sh build/gcc-mold-release /tmp/gaybar-follower-bench
for rotation in {0..10}; do
    scripts/bench-followers/run.sh /tmp/gaybar-follower-bench 12 "$rotation" /tmp/gaybar-follower-results
done
```

- `paint-index.c` compares seven fully populated scene lookup strategies.
  The two orders visit exactly the same nodes and marked boxes. One is monotonic
  preorder. The second uses depth-first traversal over a valid breadth-first
  numbered binary tree. Every frame changes one box and reads all four words of
  each retrieved box. The cold operation builds, visits and frees the index.
  The output columns are node count, marked count, preorder flag, representation,
  retained array payload in bytes, hot p50 and p99, cold p50 and p99. Times are
  nanoseconds per frame. Each contender's checksum must equal the control.
- `active-pool.c` compares sparse scanning, word bitmaps, packed records with two
  handle maps, and metadata embedded in stable rows. Live public handles stay
  identical through detach, insertion, reuse, retarget, four-edge integration and
  readback of all eight logical and physical edges. The integration-only
  executable omits the final reads. A cold sample grows and tears down the pool.
  Columns are inserted handles, surviving handles, representation, capacity
  payload bytes, hot p50 and p99, cold p50 and p99. Times are nanoseconds per
  complete cycle and exclude allocator headers.
- `contenders.py` generates the delivered lookup, sorted binary and linear
  controls, a direct ordinal array, cached source/parent rows, and natural or
  compact rank groups on either side of the rows. All variants share the
  program constructor, byte budget, immutable snapshot and downstream APIs.
  `presenter.c` exercises KDL reference aliases, root selection, absent sources,
  setting, clearing and querying a published override. It also switches a real
  pointer identity, publishes the snapshot and encodes its GSP2 follower deltas.
  The 4,096-row encoder measurement uses a caller buffer large enough for every
  delta. The renderer channel has a separate sealed-image fallback.
  The CSV reports API timings per call and frame operations per whole publication.
  Logical view zero names the root and `UINT64_MAX` selects automatic tracking.
- `layout-lifecycle.c` and `layout-quota.c` exercise Gaybar's actual layout API
  across growth, cross-target motion, selective detach/reuse, scale changes,
  reset, external arenas with canaries, allocation rejection, retry and release.

Each CSV timing is a percentile of 41 batch means after five warmup batches.
The empirical p99 is the maximum among those 41 observations. Counts, active
fractions, valid explicit traversals and padded sparse KDL scenes are separate
workloads. The microbenchmark's record and capacity bytes exclude allocator
overhead. Program allocation is Gaybar's reported retained program charge. The
paint and pool comparisons isolate their component costs. They do not measure a
Wayland frame, Vulkan presentation latency or total process RSS.
