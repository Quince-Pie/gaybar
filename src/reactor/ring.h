#ifndef GAYBAR_REACTOR_RING_H
#define GAYBAR_REACTOR_RING_H

#include <stddef.h>
#include <stdint.h>

#include <linux-6.18/io_uring.h>

/* This is the native reactor's internal transport, not a module-facing ABI.
 * One thread owns the entire lifecycle. Calls are not reentrant or signal-handler
 * safe. Calls return negative errno on failure. */
enum gb_ring_work : uint8_t { GB_RING_DEFER, GB_RING_COOPERATE };

struct gb_ring_config {
    uint32_t sq_entries;
    uint32_t cq_entries;
    enum gb_ring_work work;
    bool register_fd;
    bool register_wait;
    bool no_iowait;
};

enum gb_ring_stage : uint8_t {
    GB_RING_ALLOCATION,
    GB_RING_PLATFORM,
    GB_RING_SETUP,
    GB_RING_FEATURES,
    GB_RING_MAP,
    GB_RING_PROBE,
    GB_RING_WAIT_REGION,
    GB_RING_REGISTER_FD,
    GB_RING_ENABLE,
    GB_RING_READY
};

struct gb_ring_diagnostic {
    enum gb_ring_stage stage;
    int error;
    uint32_t missing_features;
    uint8_t missing_opcode;
};

struct gb_cqe {
    uint64_t token;
    int32_t result;
    uint32_t flags;
};
static_assert(sizeof(struct gb_cqe) == 16);
static_assert(sizeof(struct io_uring_sqe) == 64);
static_assert(sizeof(struct io_uring_cqe) == 16);

struct gb_ring {
    /* Owner-local counters plus kernel-shared indices. No cacheline padding is
     * needed between fields that the same thread always accesses. */
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    uint32_t *sq_head, *sq_tail, *sq_flags, *sq_dropped;
    uint32_t *cq_head, *cq_tail, *cq_overflow;
    uint32_t tail, submitted_head, head, sq_mask, cq_mask;
    uint32_t sq_entries, cq_entries, features;
    uint32_t sq_high_water, cq_high_water;
    uint64_t live, live_high_water;
    uint64_t enter_calls;
    uint64_t overflow_observations;
    const void *owner;
    int fd, registered_fd, broken;
    bool no_iowait;
    /* Cold mapping ownership. Kernel-pinned memory is unmapped, not returned
     * to a live allocator while asynchronous kernel teardown can reference it. */
    void *sq_map, *cq_map;
    size_t sq_size, cq_size, sqe_size;
    struct io_uring_reg_wait *wait_region;
    size_t wait_size;
};

struct gb_ring_config gb_ring_default_config(void);
[[nodiscard]] int gb_ring_open(struct gb_ring *ring, const struct gb_ring_config *config,
                               struct gb_ring_diagnostic *diagnostic);
const char *gb_ring_stage_name(enum gb_ring_stage stage);
const char *gb_ring_opcode_name(uint8_t opcode);
size_t gb_ring_format_diagnostic(const struct gb_ring_diagnostic *diagnostic, char *buf,
                                 size_t cap);

/* Reserve initializes one SQE. Every request must emit a final CQE: do not use
 * CQE_SKIP_SUCCESS, externally tagged resource notifications, or mixed CQEs in
 * this transport profile. Fill the SQE completely before any enter. Returned
 * pointers cease to be exclusively owned after publication. A full SQ returns
 * -EAGAIN; admission/backpressure belongs to the higher-level reactor. */
[[nodiscard]] int gb_ring_reserve(struct gb_ring *ring, struct io_uring_sqe **sqe);

/* Publish the current batch, submit its still-unconsumed suffix and run deferred
 * task work. deadline_ns is absolute CLOCK_MONOTONIC; UINT64_MAX means no timeout.
 * complete=0 never sleeps. A nonnegative return is the syscall submission count,
 * not a completion count. EINTR and short submissions preserve pending SQEs. */
[[nodiscard]] int gb_ring_enter(struct gb_ring *ring, uint32_t complete, uint64_t deadline_ns);

/* Whether a nonblocking progress entry is needed. Waiting always enters the
 * kernel, so a completion racing this hint cannot strand a sleeping owner. */
[[nodiscard]] int gb_ring_needs_progress(const struct gb_ring *ring);

/* Copy and release at most capacity CQEs in one batch. MORE preserves the live
 * request; its final CQE retires kernel ownership. Storage referenced by SQEs is
 * borrowed until that final CQE, independently of submission count or cancel CQEs.
 * Overflow is drained by later enter calls; actual lost CQEs poison the transport. */
[[nodiscard]] int gb_ring_reap(struct gb_ring *ring, struct gb_cqe *events, size_t capacity,
                               size_t *count);

/* Controlled shutdown aid. This only requests/waits for kernel cancellation;
 * callers must still reap target CQEs. timeout_ns is relative, never infinite. */
[[nodiscard]] int gb_ring_cancel_all(struct gb_ring *ring, uint64_t timeout_ns);

/* Refuses to release a ring with live requests or unconsumed CQEs. Precondition
 * or unregister failure preserves the object. Once close consumes the FD, the
 * object is reset to fd=-1 even if close reports an error; never retry that FD.
 * Never frees payload storage. */
[[nodiscard]] int gb_ring_close(struct gb_ring *ring);

#endif
