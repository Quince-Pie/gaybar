#ifndef GAYBAR_BROKER_SERVICE_INTERNAL_H
#define GAYBAR_BROKER_SERVICE_INTERNAL_H

#include "broker/block.h"
#include "broker/clock.h"
#include "broker/model_pacing.h"
#include "broker/service.h"
#include "broker/stream.h"
#include "net/dial.h"
#include "system/clock.h"
#include <freebsd/tree.h>
#include <stdbit.h>

enum phase : uint8_t {
    FREE,
    IDLE,
    ACTIVE,
    WAIT_CONTROL,
    READY,
    DELIVERED,
    RETIRED,
    WAIT_RESOURCE,
    DEFERRED
};
enum : uint16_t { REVOKED = 1, CANCELLED = 2, CANCEL_PENDING = 4 };
enum { CHUNK_SHIFT = 6, CHUNK_SIZE = 1 << CHUNK_SHIFT, IO_CHUNK = 16384 };
enum : uint32_t { GB_SERVICE_NONE = UINT32_MAX, GB_SERVICE_DEFAULT_TURN_STEPS = 64 };

enum domain_phase : uint8_t { DOMAIN_ACTIVE, DOMAIN_REVOKING, DOMAIN_DRAINING };
struct domain {
    uint64_t id;
    uint32_t head, live;
    enum domain_phase phase;
    bool held;
    uint32_t blocked_tail;
    uint64_t observers;
    union {
        RB_ENTRY(domain) tree;
        struct {
            struct domain *pending_previous, *pending_next;
            const struct gb_service_drain_watch *drain_watch;
        };
    };
};
RB_HEAD(owner_tree, domain);
static_assert(alignof(struct domain) >= 4);

struct snapshot_buffer {
    uint8_t *data;
    uint32_t length, limit;
};

enum network_kind : uint8_t { ENDPOINT_JOB, CONNECTION_JOB };
enum network_place : uint8_t { NETWORK_NONE, NETWORK_READY, NETWORK_RETRY };
struct network_job {
    union {
        struct {
            struct network_job *previous, *next;
        } queue;
        RB_ENTRY(network_job) retry;
    } link;
    struct gb_services *services;
    uint64_t deadline, identity;
    enum network_kind kind;
    enum network_place place;
};
RB_HEAD(network_retries, network_job);

struct connection;
struct endpoint {
    struct network_job job;
    struct capability *cap;
    struct connection *first, *cursor, *opening;
    struct gb_endpoint_options options;
    struct gb_dial_target target;
    struct gb_endpoint_resolution *resolution;
    uint64_t source;
    size_t used, allocation;
    uint32_t references, connections;
    bool active, retiring;
};

struct connection {
    struct network_job job;
    struct endpoint *endpoint;
    struct connection *previous, *next;
    struct gb_stream *stream;
    struct gb_dial *dial;
    struct capability *caps[3];
    uint64_t open_operation, open_observed;
    size_t stream_bytes, dial_bytes, dial_reserved;
    uint32_t references;
    uint8_t opened[32];
    int open_status, close_error, peer_path_fd;
    bool published, closing, closed;
};

static constexpr uint64_t frame_drop = GB_FRAME_DROP;
enum frame_plan_state : uint8_t {
    FP_FREE,
    FP_NEW,
    FP_PREPARED,
    FP_TIME,
    FP_PACING,
    FP_ERROR,
    FP_SELECTED
};
static constexpr uint8_t frame_proposed = 0x80;
enum frame_phase : uint8_t {
    FP_INPUT,
    FP_ROLLBACK,
    FP_PRUNE,
    FP_DROP,
    FP_APPLY,
    FP_REBASE,
    FP_RECOVER,
    FP_WAIT,
    FP_CLOSE
};
struct frame_change {
    uint32_t entry, tag;
    uint64_t cookie, deadline, before;
};
static_assert(sizeof(struct frame_change) == 32);
struct frame_entry {
    struct gb_model_frame model;
    union {
        struct gb_pacing_request pacing;
        uint32_t position;
        struct {
            uint32_t previous, next;
            int status;
        } error;
        struct {
            uint64_t operation;
            uint32_t index;
        } selected;
        uint32_t free_next;
    };
    union {
        uint64_t cookie;
        struct frame_change *proposal;
    };
    uint64_t deadline;
    uint32_t table, tag, previous, next, ordinal;
    uint8_t state;
};
static_assert(sizeof(struct frame_entry) == 112);
struct frame_deadline {
    uint64_t when;
    uint32_t entry;
};
struct frame_job {
    struct capability *cap;
    struct frame_job *previous, *next;
    struct gb_model_pacing *catalog;
    struct frame_entry *segments[33];
    struct frame_change *changes;
    struct frame_deadline *heap;
    uint8_t *result;
    struct gb_pacing_gate gate;
    struct gb_clock_wait clock;
    struct gb_clock_observation sample;
    size_t allocation, peak, budget, change_capacity, heap_capacity, result_capacity;
    uint64_t cutoff, generation, input_generation, timer_deadline;
    uint32_t used, free_head, first, last, count, heap_count, error_first, error_last;
    uint32_t result_limit, expected, received, cursor, results, projected, covered, drop_first;
    uint8_t fragment[GB_FRAME_TARGET_BYTES], copied;
    enum frame_phase phase;
    int clock_error;
    bool queued, replace, changed_generation, sampled, receiving;
};

struct image_job;
struct clock_grant {
    uint32_t formatting, result_length;
    union {
        struct gb_clock_wait wait;
        uint8_t result[GB_CLOCK_FORMATTED_MAX_BYTES];
    };
};

struct capability {
    struct gb_event_sink sink;
    struct gb_services *services;
    struct domain *domain;
    uint64_t handle, operation, last_operation;
    gb_ticket target, control;
    uint64_t observed;
    uint32_t next, previous, owner_next, owner_previous;
    union {
        int status;
        uint8_t eof_probe[sizeof(int)];
    };
    enum phase phase;
    enum gb_capability_kind kind;
    uint16_t flags;
    union {
        struct {
            gb_source source;
            struct snapshot_buffer buffer;
            uint64_t identity;
        } file;
        struct {
            gb_source source;
            uint64_t identity;
            struct gb_block_storage *storage;
            uint32_t before, after;
        } block;
        struct {
            uint64_t minimum_period, next_allowed;
        } timer;
        struct clock_grant *clock;
        struct frame_job *frame;
        struct image_job *image;
        struct {
            void *owner;
            struct gb_bytes result;
            uint8_t inline_result[8];
        } network;
    };
};
static_assert(sizeof(((struct capability *)0)->block) <= sizeof(((struct capability *)0)->file));

struct gb_services {
    const void *owner;
    struct gb_reactor *reactor;
    struct capability **chunks;
    uint32_t chunks_count, chunks_capacity, used, free_head, ready_head, ready_tail;
    uint64_t live, operations, ready, pending_cancels, deferred;
    struct owner_tree owners;
    struct domain *pending_owner_head, *pending_owner_tail;
    uint32_t cancel_head, cancel_tail;
    uint64_t domains, pending_owners, buffer_bytes, retry_at, retry_delay;
    int retry_error;
    struct network_job *network_head, *network_tail, *network_first;
    struct network_retries network_retries;
    uint64_t network_ready_count, network_retry_count;
    int network_retry_error;
    bool retry_first, network_turn, network_due_turn;
    struct gb_clock_queue *clock;
    uint64_t clock_epoch;
    bool clock_turn;
    struct gb_pacing *pacing;
    struct frame_job *frame_head, *frame_tail;
    uint64_t frame_queued;
    bool frame_turn, frame_discover_turn;
    struct image_job *image_head, *image_tail;
    uint64_t image_queued;
    bool image_turn;
};
static_assert(sizeof(struct capability) == 128);
static_assert(sizeof(struct domain) == 56);

static inline struct capability *gb_services__at(const struct gb_services *services, uint32_t index)
{
    return &services->chunks[index >> CHUNK_SHIFT][index & (CHUNK_SIZE - 1)];
}

static inline struct frame_entry *frame_at(struct frame_job *j, uint32_t i)
{
    unsigned segment = stdc_bit_width(i);
    uint32_t base = segment ? UINT32_C(1) << (segment - 1) : 0;
    return &j->segments[segment][i - base];
}

static inline struct frame_job *frame_owner(const struct frame_entry *e)
{
    return (struct frame_job *)((char *)e->model.cutoff - offsetof(struct frame_job, cutoff));
}

static inline enum frame_plan_state frame_state(const struct frame_entry *e)
{
    return (enum frame_plan_state)(e->state & ~frame_proposed);
}

static inline void frame_state_set(struct frame_entry *e, enum frame_plan_state state)
{
    e->state = (uint8_t)((e->state & frame_proposed) | state);
}

void gb_services_set_turn_steps_for_test(uint32_t steps);
int gb_services__lookup(struct gb_services *services, uint64_t owner, gb_capability handle,
                        struct capability **out);
struct domain *gb_services__domain_find(struct gb_services *s, uint64_t id);
void gb_services__revoke_domain(struct gb_services *services, struct domain *d);
void gb_services__network_unqueue(struct network_job *job);
void gb_services__network_queue(struct network_job *job);
void gb_services__network_schedule(struct connection *c, const struct gb_stream_status *status);
uint64_t gb_services__network_deadline(const struct gb_services *s);
int gb_services__frame_work(struct frame_job *j);

#endif
