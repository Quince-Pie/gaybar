#ifndef GAYBAR_WORKER_SUPERVISOR_INTERNAL_H
#define GAYBAR_WORKER_SUPERVISOR_INTERNAL_H

#include "reactor/dispatch.h"
#include "worker/policy.h"
#include "worker/rights.h"
#include "worker/supervisor.h"
#include "worker/wire.h"

#include <sys/socket.h>
#include <time.h>

enum phase : uint8_t {
    STARTING,
    IDLE,
    PREPARING,
    BUSY,
    DEVICE_NOTICE,
    REPLY,
    STOPPING,
    ABORTING,
    CLOSED
};

enum operation_kind { TRANSMIT, RECEIVE, WATCHDOG, PROCESS, OP_COUNT };
enum { IO_CHUNK_BYTES = 65536, GB_WORKER_GATHER_VECTORS = 1024 };
enum input_phase : uint8_t { INPUT_BUILDING, INPUT_BUSY, INPUT_DONE };

struct gb_worker_input {
    const void *owner;
    struct gb_worker *worker;
    struct iovec *spans;
    size_t storage_bytes;
    uint8_t *frame;
    size_t frame_bytes; /* Capacity before first append, then first stream-piece size. */
    uint64_t epoch, sequence, deadline;
    uint32_t capacity, count, length;
    enum input_phase phase;
};

struct operation {
    gb_ticket ticket, cancellation;
    bool cancel_sent;
};

struct gb_worker {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    const void *owner;
    uint64_t epoch, sequence, deadline;
    struct gb_wasm_limits limits;
    enum phase phase;
    enum gb_worker_image image;
    int reason, pidfd, socket_fd;
    clockid_t process_clock;
    int incoming_fd, response_fd, outgoing_fd;
    bool resource_announced, output_announced, notifying;
    void (*notify)(void *);
    void *notify_context;
    gb_source socket_source, process_source;
    struct operation operations[OP_COUNT];
    bool source_receipt, reaped, signaled, eof, response_ready, failure_pending, closed_pending;
    int exit_code, exit_status;
    struct gb_worker_usage usage;
    uint8_t *transmit;
    size_t transmit_capacity, transmit_length, transmitted;
    const uint8_t *prefix, *body;
    uint32_t prefix_length, body_length;
    struct msghdr send_message;
    union {
        struct iovec send_vectors[3];
        struct {
            struct iovec vector;
            alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(sizeof(int))];
        } send_resource;
    };
    struct gb_worker_input *input;
    uint32_t input_index;
    size_t input_start;
    uint8_t header_bytes[GB_WORKER_HEADER_BYTES];
    bool receiving_body;
    uint32_t received, output_capacity, next_record, incoming_records;
    uint8_t *output;
    struct gb_worker_header incoming, response;
    uint32_t response_records, memory_pages;
    struct gb_wasm_error diagnostic;
    struct gb_rights_receiver receive;
    struct gb_worker_group *group;
    struct gb_worker *group_next, *group_prev, *member_next, *member_prev;
    uint8_t group_prefix[44];
    uint8_t group_op;
};

enum : uint8_t {
    GROUP_OP_NONE = 0,
    GROUP_OP_ATTACH = 1,
    GROUP_OP_INVOKE_BUF = 2,
    GROUP_OP_INVOKE_BORROWED = 3,
    GROUP_OP_INVOKE_GATHER = 4,
    GROUP_OP_DETACH = 5
};

struct gb_worker_group {
    const void *owner;
    struct gb_reactor *reactor;
    struct gb_worker *host;
    struct gb_worker_input *host_input;
    struct gb_worker *queue_head, *queue_tail, *active;
    struct gb_worker *members_head;
    uint64_t epoch;
    uint32_t member_count;
    int error;
    bool ready, stopping, closed, in_progress;
};

const void *gb_worker__owner_cookie(void);
int gb_worker__arm_transmit(struct gb_worker *worker);
void gb_worker__end_input_borrow(struct gb_worker *worker);

#endif
