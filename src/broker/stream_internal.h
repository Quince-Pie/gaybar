#ifndef GAYBAR_BROKER_STREAM_INTERNAL_H
#define GAYBAR_BROKER_STREAM_INTERNAL_H

#include "broker/stream.h"
#include <sys/socket.h>

enum gb_stream_stage : uint8_t {
    GB_STREAM_STAGE_CREATING,
    GB_STREAM_STAGE_CONNECTING,
    GB_STREAM_STAGE_CONNECTED,
    GB_STREAM_STAGE_OPEN,
    GB_STREAM_STAGE_CLOSED
};

enum gb_stream_phase : uint8_t {
    GB_STREAM_PHASE_IDLE,
    GB_STREAM_PHASE_WORKING,
    GB_STREAM_PHASE_WAITING,
    GB_STREAM_PHASE_READY,
    GB_STREAM_PHASE_DELIVERED,
    GB_STREAM_PHASE_FILLING
};

enum { GB_STREAM_DIRECTIONS = 3, GB_STREAM_NO_DIRECTION = GB_STREAM_DIRECTIONS };

struct gb_stream_lane {
    gb_ticket target, cancel;
    uint64_t operation, last_operation, observed;
    uint32_t length, transferred;
    int result;
    enum gb_stream_phase phase;
    uint8_t next;
    bool cancel_requested, eof;
};

struct gb_stream {
    struct gb_event_sink sink;
    const void *thread;
    struct gb_reactor *reactor;
    struct gb_stream_options options;
    struct sockaddr_storage address;
    uint32_t address_bytes, send_capacity;
    gb_source source;
    gb_ticket deadline, deadline_cancel;
    struct gb_stream_lane lanes[GB_STREAM_DIRECTIONS];
    uint64_t retry_at, retry_delay;
    size_t allocation;
    uint8_t *receive, *send;
    void (*notify)(void *);
    void *notify_owner;
    int failure, retry_error;
    enum gb_stream_stage stage;
    uint8_t ready_head, ready_tail;
    bool stopping, read_eof, notifying;
};

#endif
