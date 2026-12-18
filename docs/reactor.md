# Linux 6.18 raw `io_uring` reactor and service lifecycle

`src/reactor/` (`reactor.c`, `ring.c`, `syscalls.c`, `deadline.c`, `counters_private.h`) implements Gaybar's single-owner event loop directly over the Linux 6.18 `io_uring` syscall and mmap ABI (`io_uring_setup`, `io_uring_enter2`, `io_uring_register`), with zero `liburing` or `epoll` dependencies.

## Ring setup and startup probing

One native thread owns an interrupt-driven ring created with:

```text
IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_NO_SQARRAY | IORING_SETUP_CQSIZE
```

- **Queue geometry**: `sq_entries = 64` (64-byte SQEs without SQ index-array indirection) and `cq_entries = 256` (16-byte CQEs, requiring `IORING_FEAT_NODROP`), registered via `IORING_REGISTER_RING_FDS` on the owner thread to avoid per-enter file-table lookups.
- **Software SQ staging & CQ overflow recovery**: Excess submissions stage in `pending_head` without dropping requests; CQ overflow triggers explicit kernel drain entries while tracking `sq_high_water`, `cq_high_water`, `live_high_water` and `pending_high_water` (`gaybar inspect ring`).
- **Diagnostics (`gb_ring_format_diagnostic`)**: Startup probes required opcodes and features, reporting the running kernel version, `kernel.io_uring_disabled` sysctl or container `seccomp` hints on `-EPERM`/`-ENOSYS`, and exact missing `IORING_FEAT_*` or `IORING_OP_*` names.
- **Wait discipline**: Interactive desktop turns wait for one completion or the nearest monotonic deadline via `IORING_ENTER_EXT_ARG` (`min_wait_usec = 0`) and `IORING_ENTER_NO_IOWAIT` on non-storage readiness waits. After any bounded userspace turn, the loop enters with `IORING_ENTER_GETEVENTS` when `IORING_SQ_TASKRUN` indicates pending deferred task work, even if the visible CQ ring is currently empty.

## Memory ordering and operation state machine

Ring indices use monotonic 32-bit unsigned counters masked at access time:

1. **Submission**: Acquire-load `sq.khead` before reusing SQE slots; zero and populate 64-byte SQEs in tail order; publish host buffer leases; release-store `sq.ktail` once per batch; invoke `io_uring_enter2` and advance unpublished counts by actual consumed SQEs on short or interrupted calls.
2. **Completion**: Acquire-load `cq.ktail`; copy ready CQEs into compact stack/native dispatch records (callbacks never hold pointers into kernel CQ memory); validate `(slot, generation)` packed in `user_data`; release-store `cq.khead` per batch.
3. **Operation lifecycle**: Each slot transitions `free -> prepared -> published -> active -> terminal -> retired`, with `cancel_requested` orthogonal to liveness:
   - Multishot CQEs carrying `IORING_CQE_F_MORE` keep the slot `active`.
   - `IORING_OP_ASYNC_CANCEL` uses its own operation ticket; its CQE confirms cancellation intent only (`0`, `-ENOENT`, `-EALREADY`), never target retirement. Host buffers and descriptors remain leased until the target operation's own terminal CQE arrives and the last native consumer releases its reference.

## Pipe/socket `NOWAIT` vs `IOSQE_ASYNC` file reads

 Auditing Linux 6.18 `io_uring/cancel.c` alongside live `gaybar inspect` pipe backpressure exposed a critical distinction:

- **Anonymous pipes, FIFOs and sockets**: Forcing `IOSQE_ASYNC` onto a full anonymous pipe parks an `io-wq` worker that returns `-EALREADY` on cancellation until the peer drains the pipe. Instead, Gaybar classifies owned duplicate descriptors via `fstatfs`: anonymous pipes (`PIPEFS_MAGIC`, which set `FMODE_NOWAIT`) issue `IORING_OP_WRITE` with `RWF_NOWAIT` and arm a cancellable writable poll on `-EAGAIN`; named FIFOs omit `RWF_NOWAIT` and poll first; Unix/TCP sockets use `SEND` / `SENDMSG` with `MSG_DONTWAIT | MSG_NOSIGNAL`.
- **Regular and `/proc` files**: Snapshot and block services read regular/`procfs` files in bounded chunks using `IOSQE_ASYNC` into pre-admitted host buffers so slow filesystem reads never stall Wayland frame callbacks on the reactor thread.

## Wayland readiness and multishot DRM syncobj counters

- **Wayland socket loan (`src/wayland/`)**: The reactor dispatches pending `wl_display` queues until `wl_display_prepare_read_queue` succeeds, flushes outbound requests (watching `POLLOUT` on `-EAGAIN`), and arms one-shot readiness via `io_uring`. Every successful `prepare_read` is guaranteed exactly one `wl_display_read_events` or `wl_display_cancel_read` across timeouts, unrelated CQEs, signals, and teardown; `io_uring` never steals bytes from `libwayland`'s socket (`SCM_RIGHTS` safety).
- **Provided-buffer multishot eventfd counters (`src/reactor/counters_private.h`)**: Reusable Graphite Vulkan slots signal GPU acquire and compositor DRM timeline release points via per-slot `eventfd`s observed by persistent `IORING_OP_READ_MULTISHOT` operations backed by page-aligned `IORING_REGISTER_PBUF_RING` buffer groups (`8 B` counter per buffer, two credits per slot, release-ordered tail return).
- **Four-way monotonic deadline heap (`src/reactor/deadline.c`)**: Contiguous timestamp and handle arrays provide `O(1)` nearest-deadline lookup for `EXT_ARG` waits and `O(log_4 n)` insertion/cancellation without per-module `timerfd` descriptors; wall-clock discontinuities (`TFD_TIMER_CANCEL_ON_SET`) are observed separately by the shared clock service (`src/broker/`).

## Indexed native service retirement (`src/broker/service.c`)

Native capability owners (`gaybar-prepare`, `gaybar-pixels`, `gaybar-resolve`, stream/bus dialers, clock/frame/block services) index active capabilities and pending requests without linear scans across providers. Revoking a scope or retiring a worker stops new admissions immediately, issues async cancellations on live tickets, holds borrowed memory/FD leases until terminal CQEs arrive, and releases the `service_bytes` property of `runtime` accounting only at `CLOSED`.
