# Provider startup deadline qualification

The configured per-provider startup timeout begins at acquisition. Providers with shorter remaining deadlines can arrive after providers with longer deadlines, including while the shared cache directory is opening or all startup slots are occupied. The real scheduler’s `gb_scopes_wait_deadline` must return the earliest eligible wake and `gb_scopes_progress` must close the precise expired provider. `contract.c` checks both gate conditions, departure of either minimum, idempotent enqueue and retirement, stable equal-deadline IDs across queue and tree, sleeping-to-start transfers, and the case with only an outlier still waiting.

```sh
repo=/path/to/gaybar
archive=$repo/build/gcc-mold-release/libgaybar.a
q=$repo/scripts/bench-scope-starts
"$q/run" "$repo" "$archive" /tmp/scope-starts check
"$q/run" "$repo" "$archive" /tmp/scope-starts build
python3 "$q/matrix.py" /tmp/scope-starts selection 2613941 --cpu 6 \
    --variants production fifo rb append successor deque both
python3 "$q/matrix.py" /tmp/scope-starts confirmation 39524927 --cpu 6 \
    --variants successor both append production --blocks 7 --reps 41
```

Choose an available CPU and keep unrelated benchmarks off that CPU. `CC`, `PYTHON`, and `PKG_CONFIG` override the tool paths. The archive and development packages must match this checkout. The helper emits every raw timing and checksum to `NAME.jsonl`. The summary reports median and p99 nanoseconds per complete admission/withdrawal/dispatch wave. Workloads use 1–1,024 real scope records, revoke every 32nd request from offset 23, and cover increasing, tied, occasionally shorter, random and reverse deadlines under open, blocked and mixed capacity. Filesystem, worker creation, compiler and socket duration are outside this isolated queue measurement.

`fifo` uses arrival order when slots are open and maintains a lazy cached minimum when gated. `rb` keeps every pending request in the intrusive red-black tree with a cached minimum and successor lookup. `append`, `successor`, `deque` and `both` are prepared from the same production functions. The first uses a monotone tail and the previous root-to-leaf minimum lookup. `successor` gets the next in-order entry before deleting the old minimum. `deque` admits new absolute minima directly at the list head. `both` combines the two. `production` compiles the checkout directly. Every family fits the queue link representation already present in each instance. Keeping the monotone list and a separate outlier tree/minimum adds two pointers to each registry compared with using only one index.

Fresh x86-64 confirmation against the actual shared scheduling functions used GCC 16.2, one pinned logical CPU, seven randomized blocks and 41 samples per case. For the earlier append-only production and the selected two-ended list with successor, median complete wave time changed from 216.6 to 207.5 ns for 64 increasing deadlines with a free slot, from 6.606 to 5.584 µs for 256 random gated positions, and from 22.843 to 4.478 µs for 1,024 reverse gated positions. The single-entry case measured about 18 ns. The earlier FIFO+cached-minimum control recorded 749.7 µs for 1,024 random gated requests and 0.895 µs for 256 random unconstrained requests. Keeping a single arrival-order list avoids comparison work at free capacity and can require a quadratic number of touches when successive expiration rediscovers the minimum.
