#ifndef GAYBAR_NET_DIAL_INTERNAL_H
#define GAYBAR_NET_DIAL_INTERNAL_H

#include "net/dial.h"
#include <freebsd/tree.h>
#include <linux/openat2.h>
#include <sys/stat.h>

enum gb_dial_stage : uint8_t {
    GB_DIAL_STAGE_START_LOOKUP,
    GB_DIAL_STAGE_LOOKUP,
    GB_DIAL_STAGE_OPEN_PATH,
    GB_DIAL_STAGE_WAIT_OPEN,
    GB_DIAL_STAGE_STAT_PATH,
    GB_DIAL_STAGE_WAIT_STAT,
    GB_DIAL_STAGE_PATH_READY,
    GB_DIAL_STAGE_DIALING,
    GB_DIAL_STAGE_FINISH
};

enum gb_dial_place : uint8_t { GB_DIAL_PLACE_NONE, GB_DIAL_PLACE_READY, GB_DIAL_PLACE_RETRY };

struct gb_dial_attempt {
    struct gb_dial *dial;
    struct gb_stream *stream;
    struct gb_dial_attempt *previous, *next;
    union {
        struct {
            struct gb_dial_attempt *previous, *next;
        } ready;
        RB_ENTRY(gb_dial_attempt) retry;
    } link;
    size_t bytes;
    uint64_t retry_at;
    uint32_t order;
    enum gb_dial_place place;
    bool held_connect;
};

RB_HEAD(gb_dial_attempt_retries, gb_dial_attempt);
int gb_dial__retry_order(const struct gb_dial_attempt *a, const struct gb_dial_attempt *b);
RB_PROTOTYPE(gb_dial_attempt_retries, gb_dial_attempt, link.retry, gb_dial__retry_order)

struct gb_dial {
    struct gb_event_sink sink;
    const void *owner;
    struct gb_reactor *reactor;
    struct gb_dial_target target;
    struct gb_dial_options options;
    struct gb_resolver *resolver;
    struct gb_resolver_result addresses;
    struct gb_dial_result result;
    struct gb_dial_attempt *first, *cancel_cursor, *winner, *ready_head, *ready_tail, *retry_first;
    struct gb_dial_attempt_retries retries;
    struct open_how how;
    struct statx metadata;
    gb_source base, file_source;
    gb_ticket io, cancel;
    size_t owned_bytes, helper_reservation, minimum_attempt, last_limit;
    uint64_t next_start, retry_at, retry_delay;
    uint32_t cursors[2], candidate, started, active, first_error_order;
    uint8_t families[2], family;
    int path_fd, file_error, first_error, failure, retry_error;
    enum gb_dial_stage stage;
    bool ready, taken, stopping, cancel_sent, resolving, receive_committed, all_issued, pressure;
    bool notifying, helper_changed, ready_turn;
    void (*notify)(void *);
    void *notify_context;
};

const void *gb_dial__owner_cookie(void);
void gb_dial__attempt_changed(void *context);
int gb_dial__attempt_step(struct gb_dial_attempt *a, uint64_t now);
void gb_dial__unqueue(struct gb_dial_attempt *a);
int gb_dial__path_event(void *context, const struct gb_io_event *event);

#endif
