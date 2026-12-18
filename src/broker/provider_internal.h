#ifndef GAYBAR_BROKER_PROVIDER_INTERNAL_H
#define GAYBAR_BROKER_PROVIDER_INTERNAL_H

#include "broker/compute.h"
#include "broker/model_pacing.h"
#include "broker/provider.h"
#include "module/buffer.h"

enum : uint32_t { GB_PROVIDER_NONE = UINT32_MAX };

struct grant {
    struct gb_service_grant service;
    struct gb_bytes name;
};

struct event {
    uint32_t next, length;
    bool service, action;
    union {
        struct gb_service_result result;
        uint8_t encoded[56];
        uint32_t action_index;
    };
};

enum action_phase : uint8_t {
    ACTION_FREE,
    ACTION_WAITING,
    ACTION_QUEUED,
    ACTION_OFFERED,
    ACTION_DONE,
    ACTION_RETIRED
};

struct action_slot {
    union {
        struct gb_bytes image;
        struct gb_action_result result;
    };
    uint64_t checked_sequence;
    uint32_t generation, next, previous;
    enum action_phase phase;
};

struct table {
    uint8_t *name;
    uint32_t name_length, identity;
    struct gb_model *model;
};

struct update {
    uint32_t record_offset, old_index, new_index, identity;
    struct gb_model *model;
    uint8_t *new_name;
};

enum transaction_phase : uint8_t {
    TX_NONE,
    TX_SCAN,
    TX_ALLOCATE,
    TX_INIT,
    TX_AUTHORITY,
    TX_SORT,
    TX_MATCH,
    TX_PREPARE,
    TX_WAIT,
    TX_COPY_NAME,
    TX_BIND_IMAGES,
    TX_BUILD,
    TX_PUBLICATION,
    TX_COMMIT,
    TX_RETIRE,
    TX_BUFFER_INIT,
    TX_REQUESTS,
    TX_WRITE,
    TX_SAVE,
    TX_CLEANUP
};

struct transaction {
    const uint8_t *bytes;
    bool parked, publishes_stream;
    uint32_t part_copied, request_bytes;
    uint64_t deadline, preparation_sequence;
    size_t candidate_bytes, retired_bytes;
    uint32_t length, count, position, scanned, models, requests, initialized, prepared;
    uint32_t action_head, action_tail;
    uint32_t completed_actions;
    uint32_t cursor, old_cursor, new_count, output, copied;
    union {
        struct {
            uint32_t width, base, left, middle, right, end, sort_output;
            uint32_t comparison, lcp_left, lcp_right;
        };
        struct {
            const uint8_t *image_cursor;
            uint64_t image_capability;
            uint32_t image_group, image_bound, image_end, image_stride, image_origin;
        };
    }; /* Sorting/matching ends before image binding begins. */
    void *publication;
    uint32_t publication_staged;
    uint32_t attempts, compute_ceiling;
    uint64_t compute_wake;
    int reported, error;
    int quiesce_error;
    enum transaction_phase phase;
    bool alternate, duplicate, committed, more, continuation, continuation_credit, compute_report,
        quiesced;
};

enum outbound_phase : uint8_t {
    OUT_NONE,
    OUT_SELECT,
    OUT_ALLOCATE,
    OUT_ENCODE,
    OUT_COPY,
    OUT_SUBMIT,
    OUT_DETACH,
    OUT_WAIT,
    OUT_ACK
};

struct input_ack {
    uint64_t capability, operation;
};

struct outbound_run {
    struct gb_bytes restore, copy;
    uint32_t remaining, count, length, metadata_length, metadata_used, metadata_start;
    uint32_t cursor, next_event, acknowledgments, acknowledged, borrowed, copied;
    uint32_t events, actions, request_credits;
    enum outbound_phase phase;
    bool source_done;
};

struct outbound {
    struct gb_worker_input *input;
    uint8_t *metadata;
    struct input_ack *acks;
    uint32_t metadata_capacity, ack_capacity;
    struct outbound_run run;
};

struct gb_checkpoint {
    size_t references;
    uint32_t length;
    uint8_t data[];
};

/* Only a provisional INIT with a following RESTORE needs to detach its service
 * records from the worker reply. Replay uses their original order and credits. */
struct init_effects {
    int *status;
    uint32_t count, cursor, offset, reserved;
    uint8_t records[];
};

struct gb_provider {
    const void *owner;
    struct gb_services *services;
    const struct gb_service_owner_lease *group;
    struct gb_service_owner_lease owned_group;
    struct gb_worker *worker;
    struct gb_model_service *preparer;
    struct gb_provider_limits limits;
    const struct gb_provider_publication_ops *publication_ops;
    void *publication_owner;
    struct gb_model_pacing *pacing;
    struct gb_compute *compute;
    struct grant *grants;
    uint32_t grant_count;
    struct gb_bytes config;
    struct event *events;
    uint32_t event_used, event_free, head, tail, queued, reserved, credit_seen;
    struct action_slot *actions;
    uint32_t action_used, action_free, action_retained, action_stop_cursor;
    uint32_t action_head, action_tail;
    uint64_t action_confirmed_sequence, action_completed;
    uint32_t action_wait_tail; /* index + 1, zero for an empty circular FIFO */
    bool action_turn;
    uint32_t *records, *sort;
    int *command_status;
    uint32_t record_capacity, sort_capacity, command_capacity;
    struct update *updates;
    uint32_t update_capacity;
    struct table *tables, *next_tables;
    uint32_t table_count, table_capacity, next_capacity;
    size_t model_bytes;
    struct {
        int fd; /* Owned while total is nonzero. */
        uint32_t total, written;
    } model_stream;
    uint64_t epoch, sequence, revision, published, deadline;
    uint64_t control_sequence, checkpoint_sequence;
    struct gb_checkpoint *checkpoint, *checkpoint_candidate;
    uint32_t checkpoint_limit;
    struct init_effects *init_effects;
    struct transaction transaction;
    struct outbound outbound;
    enum gb_provider_call call;
    int reported, fatal, control_status, control_pending;
    int quiesce_error;
    uint32_t fatal_offset;
    struct gb_wasm_error diagnostic;
    bool ready, initialized, busy, stopping, shutdown_sent, worker_stop_sent, closed, paused,
        events_started, worker_closed, preparer_closed, revoked, more, continuation,
        continuation_credit, resuming, in_publication, quiescing, quiesce_sent, quiesced,
        defer_effects, staging_restore;
};

const void *gb_provider__owner_cookie(void);
uint8_t *gb_provider__record_write(uint8_t *p, enum gb_record_kind kind, uint64_t operation,
                                   uint32_t size);
int gb_provider__event_release(struct gb_provider *p);
int gb_provider__resume_inbox(struct gb_provider *p);
uint64_t gb_provider__action_operation(const struct gb_provider *p, uint32_t index);
void gb_provider__actions_stop(struct gb_provider *p);
bool gb_provider__outbound_holds_input(const struct gb_provider *p);
void gb_provider__outbound_source_done(struct gb_provider *p);
int gb_provider__outbound_progress(struct gb_provider *p);
int gb_provider__invoke(struct gb_provider *p, enum gb_provider_call call, struct gb_bytes state);
void gb_provider__merge_begin(struct transaction *t);
bool gb_provider__merge_step(struct gb_provider *p, uint32_t *credit);
int gb_provider__match_step(struct gb_provider *p, uint32_t *credit);
uint32_t *gb_provider__ordered_updates(struct gb_provider *p);
uint32_t *gb_provider__ordered_lcps(struct gb_provider *p);
void gb_provider__transaction_cancel(struct gb_provider *p, int error);
int gb_provider__process_reply(struct gb_provider *p, const struct gb_worker_notice *notice);
int gb_provider__transaction_progress(struct gb_provider *p);

#endif
