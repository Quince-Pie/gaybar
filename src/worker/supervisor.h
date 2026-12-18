#ifndef GAYBAR_WORKER_SUPERVISOR_H
#define GAYBAR_WORKER_SUPERVISOR_H

#include "reactor/reactor.h"
#include "runtime.h"

struct gb_worker;
struct gb_worker_group;
struct gb_worker_input;
/* Samples the exact live child's process clock on the exclusive reaper
 * thread. The clock identity is derived once from the worker's pidfd. */
int gb_worker_cpu_time(struct gb_worker *worker, uint64_t *ns);
struct gb_worker_output {
    uint8_t *bytes;
    uint32_t length, capacity;
};
/* Transfer the allocation behind a delivered successful RESULT, exactly once.
 * It then outlives shutdown/destroy. A new accepted call invalidates an untaken
 * transfer authorization. Caller frees with gb_worker_output_destroy. */
int gb_worker_take_output(struct gb_worker *worker, uint64_t sequence,
                          struct gb_worker_output *output);
void gb_worker_output_destroy(struct gb_worker_output *output);
/* Observe accepted kernel events. Callback only enqueues parent work; worker
 * APIs reject reentry. Local API mutations remain the caller's responsibility.
 * Registration notifies immediately; context is borrowed through detachment. */
int gb_worker_observe(struct gb_worker *worker, void (*notify)(void *), void *context);
int gb_worker_allocation(const struct gb_worker *worker, size_t *bytes);
/* Upper bound for a resolver using borrowed input: owner + bootstrap transport
 * + maximum reply/diagnostic storage. Excludes spawn/library transient scratch. */
int gb_worker_resolver_storage(uint32_t max_output, size_t *bytes);
int gb_worker_renderer_channels(struct gb_worker *worker, uint32_t input, uint32_t output);
/* Same borrowed-input bootstrap shape, including descriptor-capable replies. */
int gb_worker_preparer_storage(uint32_t max_output, size_t *bytes);
enum gb_worker_notice_kind : uint8_t {
    GB_WORKER_NOTICE_READY,
    GB_WORKER_NOTICE_RESULT,
    GB_WORKER_NOTICE_FAILED,
    GB_WORKER_NOTICE_CLOSED,
    GB_WORKER_NOTICE_GPU_LOSS
};
struct gb_worker_usage {
    uint64_t user_us, system_us, peak_rss_kib;
    bool available;
};
struct gb_worker_notice {
    enum gb_worker_notice_kind kind;
    bool has_resource; /* Transfer with gb_worker_take_resource before the next accepted call. */
    uint64_t sequence;
    int status;
    const uint8_t *bytes;
    uint32_t length, records;
    union {
        struct gb_wasm_error diagnostic; /* READY/RESULT failure detail. */
        struct gb_worker_usage usage;    /* CLOSED, per-child kernel accounting. */
        struct {
            uint64_t renderer, epoch;
        } loss; /* Does not complete the invocation. */
    };
};

/* A sole reactor owner drives this worker. Epochs come from the broker and must
 * not be reused. executable is the dedicated child program, module_fd read-only.
 * A negative result with *out != nullptr means startup partially succeeded:
 * keep progressing/dispatching until CLOSED, then destroy. This preserves live
 * kernel leases and the child handle even when an admission allocation fails. */
[[nodiscard]] int gb_worker_start(struct gb_worker **out, struct gb_reactor *reactor,
                                  uint64_t epoch, const char *executable, int module_fd,
                                  const struct gb_wasm_limits *limits, uint64_t deadline_ns);
/* artifact_fd must be the sealed successful output of our compiler service.
 * A sealed attacker-created file does not establish native-code provenance. */
[[nodiscard]] int gb_worker_start_aot(struct gb_worker **out, struct gb_reactor *reactor,
                                      uint64_t epoch, const char *executable, int artifact_fd,
                                      const struct gb_wasm_limits *limits, uint64_t deadline_ns);
/* The compiler reads source_fd, writes the empty sealable output_fd and uses the private
 * same-UID cache directory. Its READY record contains the key, hit bit, cache error,
 * source size and code size. source_receipt appends the 32-byte encoded-input identity.
 * Only a successful READY authorizes the caller to consume the sealed result. */
[[nodiscard]] int gb_worker_start_compiler(struct gb_worker **out, struct gb_reactor *reactor,
                                           uint64_t epoch, const char *executable, int source_fd,
                                           int output_fd, int cache_directory,
                                           const struct gb_wasm_limits *limits,
                                           uint64_t deadline_ns, bool source_receipt);
struct gb_renderer_limits {
    uint64_t retained_bytes; /* Retained pixel scratch + source text; not total process RSS. */
    uint32_t max_input_bytes, max_output_bytes;
    uint64_t scene_bytes;     /* Aggregate mapped images, native run tables and scene directory. */
    uint64_t workspace_bytes; /* Aggregate geometry/paint state and scene raster reservation. */
};
/* Trusted native graphics service, never a Wasm image or native guest emulator.
 * arena_fd is a size-sealed writable memfd. Only font-discovery environment
 * variables are inherited; the worker owns no Wayland descriptor. */
[[nodiscard]] int gb_worker_start_renderer(struct gb_worker **out, struct gb_reactor *reactor,
                                           uint64_t epoch, const char *executable, int arena_fd,
                                           const struct gb_renderer_limits *limits,
                                           uint64_t deadline_ns);
int gb_worker_start_graphite(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_renderer_limits *limits,
                             uint64_t image_bytes, uint64_t deadline_ns);
struct gb_preparer_limits {
    uint64_t artifact_bytes;
    uint32_t max_input_bytes, max_output_bytes;
};
/* Source receipts and disk seeds have a separate bootstrap role. The optional
 * directory is installed on FD 4. A capture may return a private snapshot. */
[[nodiscard]] int gb_worker_start_file_preparer(struct gb_worker **out, struct gb_reactor *reactor,
                                                uint64_t epoch, const char *executable,
                                                int directory,
                                                const struct gb_preparer_limits *limits,
                                                uint64_t deadline_ns);
/* Model preparation inherits only control FD 3. The consumer validates the
 * sealed prepared image transferred by a successful RESOURCE reply. */
[[nodiscard]] int gb_worker_start_preparer(struct gb_worker **out, struct gb_reactor *reactor,
                                           uint64_t epoch, const char *executable,
                                           const struct gb_preparer_limits *limits,
                                           uint64_t deadline_ns);
/* Trusted native system name lookup. Only FD 3 and the standard resolver
 * environment LOCALDOMAIN/RES_OPTIONS/HOSTALIASES are inherited. Neither
 * direction of this role can transfer descriptors. */
int gb_worker_start_resolver(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_preparer_limits *limits,
                             uint64_t deadline_ns);
/* Configuration preparation accepts one source descriptor per invocation
 * and returns a sealed declaration artifact on success. */
int gb_worker_start_configuration(struct gb_worker **out, struct gb_reactor *reactor,
                                  uint64_t epoch, const char *executable,
                                  const struct gb_preparer_limits *limits, uint64_t deadline_ns);
/* Isolated graphics allocation owner. Format tables travel in, exported
 * DMA-BUFs and DRM synchronization objects travel out, one FD per record. */
int gb_worker_start_gpu(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                        const char *executable, const struct gb_preparer_limits *limits,
                        uint64_t deadline_ns);
/* One native seat mapper. artifact_bytes is its process address-space ceiling.
 * It receives keymap descriptors on RESOURCE requests and returns bytes only. */
int gb_worker_start_keyboard(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_preparer_limits *limits,
                             uint64_t deadline_ns);
/* A matching delivered successful RESULT authorizes exactly one take. Failure
 * transfers nothing. An unclaimed resource is closed by the next accepted
 * invocation/shutdown or destruction. Producer exit does not invalidate it. */
[[nodiscard]] int gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd);
/* One in-flight invocation per module; the broker coalesces/queues model events.
 * Accepted input is privately copied. Deadline covers queueing, execution and
 * response receipt. A response commits only before that absolute deadline. */
[[nodiscard]] int gb_worker_invoke(struct gb_worker *worker, const void *bytes, uint32_t length,
                                   uint64_t deadline_ns, uint64_t *sequence);
/* Native renderer or keyboard admission with one resource descriptor. Metadata
 * is copied and descriptor is privately duplicated with CLOEXEC before commit;
 * the caller may close its original after return. RESOURCE names this native
 * request in the worker frame. The first positive send transfers rights once,
 * even when the frame is short. The private duplicate lives through RESULT or
 * CLOSED, including timeout/cancellation. Contents/seals belong to the renderer
 * protocol's validation. Model preparation accepts a sealed model. */
[[nodiscard]] int gb_worker_invoke_resource(struct gb_worker *worker, const void *bytes,
                                            uint32_t length, int descriptor, uint64_t deadline_ns,
                                            uint64_t *sequence);
/* Scatter a caller-owned prefix and body after the native frame header, without
 * copying either through the reactor thread. Their concatenation is one input.
 * On success both spans stay accessible and immutable until RESULT or CLOSED;
 * FAILED alone does not end a kernel borrow. On failure no borrow is taken.
 * Spans may overlap each other, but may not alias this worker's own storage. */
[[nodiscard]] int gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                            uint32_t prefix_length, const void *body,
                                            uint32_t body_length, uint64_t deadline_ns,
                                            uint64_t *sequence);
/* Incrementally prepare a gather input without holding the worker's mutable
 * transport reservation across reactor turns. prepare returns the sequence to
 * encode in caller-owned metadata; commit rejects a changed worker sequence.
 * Append validates each span's extent/quota once in constant work. Empty spans
 * use no slot. Bytes remain accessible while building and become immutable at
 * commit. Rejected operations preserve the prior prepared plan. Successful
 * prepare resets it with at least the requested reusable capacity; successful
 * commit borrows all spans through RESULT/CLOSED.
 * The worker must outlive an unfinished build; a committed plan is protected
 * against reset/destruction until its input lease ends. Capacity is reusable. */
[[nodiscard]] int gb_worker_input_prepare(struct gb_worker_input **input, struct gb_worker *worker,
                                          uint32_t span_capacity, uint64_t deadline_ns,
                                          uint64_t *sequence);
[[nodiscard]] int gb_worker_input_append(struct gb_worker_input *input, const void *bytes,
                                         uint32_t length);
/* Optional writable framing headroom in one caller-owned allocation. Register
 * before appending: the first nonempty span must start 32 bytes into this object.
 * The reserved prefix is not payload and may be overwritten on commit. This
 * permits a contiguous packet to use SEND without another payload copy. */
[[nodiscard]] int gb_worker_input_frame(struct gb_worker_input *input, void *allocation,
                                        size_t capacity);
[[nodiscard]] int gb_worker_input_commit(struct gb_worker_input *input);
/* Returns 1 while committed input is borrowed, 0 otherwise, or a negative error. */
[[nodiscard]] int gb_worker_input_pending(const struct gb_worker_input *input);
/* Query does not reserve the sequence; a later prepare/commit verifies it. */
[[nodiscard]] int gb_worker_input_sequence(const struct gb_worker *worker, uint64_t *sequence);
/* Ends an unsubmitted build without freeing reusable capacity. */
[[nodiscard]] int gb_worker_input_discard(struct gb_worker_input *input);
[[nodiscard]] int gb_worker_input_destroy(struct gb_worker_input **input);
/* Construct a native event batch directly in transport-owned storage. No bytes
 * are submitted until commit. The sole owner must not dispatch/reenter while
 * holding this mutable borrow. Commit/abort ends the borrow. */
[[nodiscard]] int gb_worker_prepare_invoke(struct gb_worker *worker, uint32_t length,
                                           uint64_t deadline_ns, uint8_t **bytes,
                                           uint64_t *sequence);
/* Commits a prepared native request with one privately duplicated descriptor.
 * A rejected commit releases the preparation and any duplicate it acquired. */
int gb_worker_commit_resource(struct gb_worker *worker, int descriptor);
[[nodiscard]] int gb_worker_commit_invoke(struct gb_worker *worker);
[[nodiscard]] int gb_worker_abort_invoke(struct gb_worker *worker);
[[nodiscard]] int gb_worker_shutdown(struct gb_worker *worker, uint64_t deadline_ns);
[[nodiscard]] int gb_worker_abort(struct gb_worker *worker, int reason);
/* Call progress after resource pressure and before waiting. Allocation failure
 * retains pending cancellation/monitoring work for retry. */
[[nodiscard]] int gb_worker_progress(struct gb_worker *worker);
/* event.context is the worker pointer; caller routes by that value. Accept
 * validates ticket and owner, and retires its own terminal reactor events. */
[[nodiscard]] int gb_worker_accept(struct gb_worker *worker, const struct gb_io_event *event);
/* Returns 1/0/negative. Results are borrowed until next invoke/shutdown/destroy.
 * CLOSED means the child is reaped and every operation (including cancellation)
 * has retired. Other application code must not reap this child. */
[[nodiscard]] int gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice);
/* Trusted multi-provider worker group: hosts multiple isolated AOT module
 * instances inside one shared gaybar-worker OS process and WAMR runtime.
 * Members share one process failure domain while keeping independent module
 * linear memories, capability epochs and clean DETACH unloading. */
[[nodiscard]] int gb_worker_group_create(struct gb_worker_group **out, struct gb_reactor *reactor,
                                         uint64_t epoch, const char *executable,
                                         uint32_t max_input_bytes, uint32_t max_output_bytes,
                                         uint64_t deadline_ns);
[[nodiscard]] int gb_worker_group_progress(struct gb_worker_group *group);
[[nodiscard]] int gb_worker_group_status(const struct gb_worker_group *group, uint32_t *members,
                                         bool *ready, bool *closed, int *error);
[[nodiscard]] int gb_worker_group_pidfd(const struct gb_worker_group *group, int *pidfd);
[[nodiscard]] int gb_worker_group_stop(struct gb_worker_group *group, uint64_t deadline_ns);
[[nodiscard]] int gb_worker_group_abort(struct gb_worker_group *group, int reason);
[[nodiscard]] int gb_worker_group_destroy(struct gb_worker_group **group);
[[nodiscard]] int gb_worker_start_grouped(struct gb_worker **out, struct gb_worker_group *group,
                                          uint64_t epoch, int artifact_fd,
                                          const struct gb_wasm_limits *limits,
                                          uint64_t deadline_ns);
[[nodiscard]] int gb_worker_identity(const struct gb_worker *worker, uint64_t *epoch);
[[nodiscard]] int gb_worker_memory_pages(const struct gb_worker *worker, uint32_t *pages);
[[nodiscard]] int gb_worker_destroy(struct gb_worker **worker);

#endif
