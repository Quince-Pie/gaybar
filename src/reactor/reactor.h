#ifndef GAYBAR_REACTOR_REACTOR_H
#define GAYBAR_REACTOR_REACTOR_H

#include "ring.h"

typedef uint64_t gb_ticket;
typedef uint64_t gb_source;
struct gb_reactor;

/* owner is a native broker-assigned instance epoch, not a reusable module index.
 * A replacement worker receives a new epoch; modules cannot choose this value. */

enum gb_io_kind : uint8_t {
    GB_IO_NOP,
    GB_IO_READ,
    GB_IO_WRITE,
    GB_IO_RECV,
    GB_IO_SEND,
    GB_IO_POLL,
    GB_IO_POLL_MULTI,
    GB_IO_CANCEL,
    GB_IO_TIMER,
    GB_IO_READ_ASYNC,
    GB_IO_WRITE_ASYNC,
    GB_IO_RECVMSG,
    GB_IO_SENDMSG,
    GB_IO_OPENAT2,
    GB_IO_STATX,
    GB_IO_MKDIRAT,
    GB_IO_SOCKET,
    GB_IO_CONNECT,
    GB_IO_FSYNC,
    GB_IO_PUNCH,
    GB_IO_COUNTER_MULTI
};

struct gb_io_event {
    gb_ticket ticket;
    uint64_t owner;
    void *context;
    int32_t result;
    uint32_t flags; /* Linux CQE flags; MORE means the operation remains active. */
};
static_assert(sizeof(struct gb_io_event) == 32);

struct gb_reactor_stats {
    uint64_t operations;
    uint64_t sources;
    uint64_t kernel_requests; /* Reserved/published requests awaiting a terminal CQE. */
    uint64_t pending_operations;
    uint64_t operations_high_water;
    uint64_t sources_high_water;
    uint64_t kernel_high_water;
    uint64_t pending_high_water;
    uint32_t sq_high_water;
    uint32_t cq_high_water;
    size_t operation_storage_bytes;
    size_t source_storage_bytes;
    uint64_t counter_storage_bytes;
    uint64_t timers;
    size_t deadline_storage_bytes;
};

[[nodiscard]] int gb_reactor_create(struct gb_reactor **out, const struct gb_ring_config *config,
                                    struct gb_ring_diagnostic *diagnostic);

/* Adopt transfers the FD only on success. Duplicate is appropriate for a library
 * that owns its original descriptor. Source release prevents new operations;
 * the FD stays live until every existing operation has been retired. */
[[nodiscard]] int gb_reactor_source_adopt(struct gb_reactor *reactor, uint64_t owner, int fd,
                                          gb_source *out);
[[nodiscard]] int gb_reactor_source_duplicate(struct gb_reactor *reactor, uint64_t owner, int fd,
                                              gb_source *out);
[[nodiscard]] int gb_reactor_source_release(struct gb_reactor *reactor, uint64_t owner,
                                            gb_source source);
/* Transfers an OPEN source's descriptor without duplicating or closing it.
 * Requires zero operation references, invalidates the old source identity, and
 * preserves output on failure. Useful for validated descriptor handoff. */
[[nodiscard]] int gb_reactor_source_take(struct gb_reactor *reactor, uint64_t owner,
                                         gb_source source, int *descriptor);
/* Borrow only for synchronous native work on this owner thread. Do not close,
 * dispatch, reenter, release the source, or retain the number across a turn.
 * A consumer that needs longer ownership must duplicate it before returning. */
int gb_reactor_source_borrow(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                             int *descriptor);

/* All accepted operations return one terminal event, and polls may also return
 * MORE events. Borrowed buffers must remain accessible and, for writes, immutable
 * until terminal completion. These are single Linux read/write/send/recv attempts:
 * short results and EOF are preserved for the stream/block service to interpret.
 * Byte lengths use the kernel SQE's 32-bit range; larger streams are chunked by
 * their consumer without narrowing total stream or file size. MSG_ZEROCOPY is
 * rejected: notification-based send lifetimes require a distinct operation. */
[[nodiscard]] int gb_reactor_io(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                                enum gb_io_kind kind, void *buffer, uint32_t length,
                                uint64_t offset, uint32_t flags, void *context, gb_ticket *out);
/* Whole-file durability barrier. Submit after the writes it must cover have
 * completed. The source stays pinned through terminal completion/retirement. */
static inline int gb_reactor_sync(struct gb_reactor *r, uint64_t owner, gb_source source,
                                  bool data_only, void *context, gb_ticket *out)
{
    return gb_reactor_io(r, owner, source, GB_IO_FSYNC, nullptr, 0, 0,
                         data_only ? IORING_FSYNC_DATASYNC : 0, context, out);
}
/* Deallocate a byte range while preserving file length. Completion carries the
 * actual backing filesystem status. Both operands use Linux file offset width. */
int gb_reactor_punch(struct gb_reactor *r, uint64_t owner, gb_source source, uint64_t offset,
                     uint64_t length, void *context, gb_ticket *out);
struct msghdr;
/* One sendmsg/recvmsg attempt, preserving short transfers and ancillary data.
 * The msghdr, iovec, control and data storage remain borrowed until terminal
 * completion. SENDMSG also borrows every descriptor in SCM_RIGHTS until then.
 * The receiver owns installed descriptors even if its higher-level operation
 * was canceled meanwhile. Receives always request atomic CLOEXEC installation.
 * ZEROCOPY needs a separate lifetime and is rejected. */
[[nodiscard]] int gb_reactor_message(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                                     enum gb_io_kind kind, struct msghdr *message, uint32_t flags,
                                     void *context, gb_ticket *out);
struct open_how;
struct statx;
struct sockaddr;
/* Socket creation uses the same owned-result descriptor boundary as OPENAT2.
 * CLOEXEC is required. CONNECT borrows the address until terminal completion
 * and pins the socket source through retirement, including cancellation. */
[[nodiscard]] int gb_reactor_socket(struct gb_reactor *reactor, uint64_t owner, int domain,
                                    int type, int protocol, void *context, gb_ticket *out);
[[nodiscard]] int gb_reactor_connect(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                                     const struct sockaddr *address, uint32_t length, void *context,
                                     gb_ticket *out);
/* A nonzero directory is an owned source and stays pinned through retirement.
 * Directory 0 requires an absolute path; no operation implicitly depends on the
 * process's mutable working directory. Path/options/output storage is borrowed
 * through the terminal completion, including cancellation. Linux 6.18 copies
 * path/options at submission, but this API keeps one explicit lease boundary.
 * Open requires O_CLOEXEC. force_async bypasses the kernel's cached-open attempt.
 * STATX/MKDIRAT already force async issue in Linux 6.18. */
[[nodiscard]] int gb_reactor_openat2(struct gb_reactor *reactor, uint64_t owner,
                                     gb_source directory, const char *path,
                                     const struct open_how *how, bool force_async, void *context,
                                     gb_ticket *out);
[[nodiscard]] int gb_reactor_statx(struct gb_reactor *reactor, uint64_t owner, gb_source directory,
                                   const char *path, uint32_t flags, uint32_t mask,
                                   struct statx *metadata, void *context, gb_ticket *out);
[[nodiscard]] int gb_reactor_mkdirat(struct gb_reactor *reactor, uint64_t owner,
                                     gb_source directory, const char *path, uint32_t mode,
                                     void *context, gb_ticket *out);
/* A successful open/socket event.result is its descriptor, initially owned by the
 * operation. This transfers it exactly once after delivery. Retiring without
 * taking it closes it, even after cancellation lost a race to successful open.
 * Like source retirement, that close is a syscall and is not a hard time bound. */
[[nodiscard]] int gb_reactor_take_descriptor(struct gb_reactor *reactor, uint64_t owner,
                                             gb_ticket ticket, int *descriptor);
[[nodiscard]] int gb_reactor_nop(struct gb_reactor *reactor, uint64_t owner, void *context,
                                 gb_ticket *out);
[[nodiscard]] int gb_reactor_watch(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                                   uint32_t events, bool multishot, void *context, gb_ticket *out);

/* Persistent readiness for bounded native eventfd counters. Each positive
 * result is the consumed counter (1..INT32_MAX); a larger value reports
 * EOVERFLOW without truncation. burst reserves provided-buffer credits for
 * the maximum unconsumed events this producer can publish. One Linux buffer
 * group supports at most 32768 credits. MORE and cancellation use the regular
 * ticket lifecycle. The reactor owns and immediately recycles all buffers. */
int gb_reactor_watch_counter(struct gb_reactor *reactor, uint64_t owner, gb_source source,
                             uint32_t burst, void *context, gb_ticket *out);
/* One-shot absolute CLOCK_MONOTONIC deadlines. Expiration has result=0 and is
 * never delivered early. Equal deadlines may be delivered in any order.
 * Rescheduling keeps the identity; a terminal timer cannot be resurrected. */
[[nodiscard]] int gb_reactor_at(struct gb_reactor *reactor, uint64_t owner, uint64_t when_ns,
                                void *context, gb_ticket *out);
[[nodiscard]] int gb_reactor_reschedule(struct gb_reactor *reactor, uint64_t owner, gb_ticket timer,
                                        uint64_t when_ns);
/* Returns 1 with the earliest deadline, 0 when empty, or a negative errno. */
[[nodiscard]] int gb_reactor_next_deadline(const struct gb_reactor *reactor, uint64_t *when_ns);

/* Cancel has its own ticket/result. Its result never retires the target. A
 * queued target can be canceled without a kernel submission. Cross-owner and
 * stale targets fail before any effect. Canceling an already terminal, still
 * retained target produces a local -ENOENT result on the cancellation ticket. */
[[nodiscard]] int gb_reactor_cancel(struct gb_reactor *reactor, uint64_t owner, gb_ticket target,
                                    void *context, gb_ticket *out);

/* Publish a bounded queue prefix without waiting. */
[[nodiscard]] int gb_reactor_flush(struct gb_reactor *reactor);

/* deadline_ns: absolute monotonic, zero for a nonblocking turn, UINT64_MAX for
 * an unbounded wait. A turn is bounded by output capacity and SQ size. count is
 * valid even on error: useful earlier completions must still be handled.
 * Events are copied values; process them in delivery order for each operation. */
[[nodiscard]] int gb_reactor_poll(struct gb_reactor *reactor, struct gb_io_event *events,
                                  size_t capacity, uint64_t deadline_ns, size_t *count);

/* Call once, after receiving the terminal event and finishing all consumers of
 * the operation's context/buffer. MORE events need no retirement call. Refuses
 * active or not-yet-delivered tickets; duplicate retirement is stale. A reported
 * descriptor-close error still consumes the retired ticket, as Linux close does. */
[[nodiscard]] int gb_reactor_retire(struct gb_reactor *reactor, uint64_t owner, gb_ticket ticket);

/* Stop admission; queued I/O and timers cancel in bounded polling turns.
 * Cancellation controls remain usable. Then flush
 * pending SQEs and request kernel cancellation, poll and retire terminal events,
 * and destroy. Failed/expired cancellation retains resources for a later retry. */
[[nodiscard]] int gb_reactor_stop(struct gb_reactor *reactor);
[[nodiscard]] int gb_reactor_cancel_kernel(struct gb_reactor *reactor, uint64_t timeout_ns);
/* A busy/erroring live transport leaves *reactor intact. Once destruction
 * consumes the object it sets *reactor=nullptr, including a reported FD close
 * error: Linux close must never be retried against a possibly reused number. */
[[nodiscard]] int gb_reactor_destroy(struct gb_reactor **reactor);
[[nodiscard]] int gb_reactor_get_stats(const struct gb_reactor *reactor,
                                       struct gb_reactor_stats *out);

#endif
