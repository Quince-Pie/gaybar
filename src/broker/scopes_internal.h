#ifndef GAYBAR_BROKER_SCOPES_INTERNAL_H
#define GAYBAR_BROKER_SCOPES_INTERNAL_H

#include "broker/scopes.h"
#include <freebsd/tree.h>

struct scope_instance;
struct binding_group;

struct scope_binding {
    struct binding_group *group;
    uint32_t origin, active;
};

struct binding_group {
    struct gb_declarations *declarations;
    size_t references, bytes;
    struct scope_binding bindings[];
};

struct gb_scope_catalog {
    struct gb_scopes *registry;
    struct gb_declarations *declarations;
    const struct gb_file_scan *files;
    uint64_t lineage;
    size_t references, bytes;
    uint32_t count;
    struct scope_binding *bindings[];
};

enum notice_kind { NOTICE_CONTEXT, NOTICE_INSTANCE };

struct notice_link {
    struct notice_link *previous, *next;
    uint32_t changes;
    enum notice_kind kind;
};

struct saved_checkpoint {
    struct saved_checkpoint *next;
    struct gb_checkpoint *state;
    size_t references;
    uint32_t key_len;
    uint8_t key[];
};

struct scope_context {
    struct notice_link notice;
    RB_ENTRY(scope_context) tree;
    struct scope_context *all_previous, *all_next, *queue_previous, *queue_next;
    struct scope_instance *head, *retire_cursor, *seed_blocker;
    struct saved_checkpoint *checkpoints;
    const uint32_t *eager;
    uint64_t id, nodes, current, starting, retiring, failures, eager_present;
    uint32_t eager_count, cursor, error_provider;
    enum gb_provider_scope kind;
    int error;
    bool live, queued, exit_drain;
};

enum scheduled {
    SCHEDULE_NONE,
    SCHEDULE_READY,
    SCHEDULE_START,
    SCHEDULE_WAIT,
    SCHEDULE_START_TREE
};

struct scope_instance {
    struct notice_link notice;
    RB_ENTRY(scope_instance) key, epoch, backend_epoch;
    union {
        RB_ENTRY(scope_instance) waiting;
        struct {
            struct scope_instance *queue_previous, *queue_next;
        };
    };
    struct scope_instance *scope_previous, *scope_next;
    struct scope_context *context;
    struct gb_configured_module *backend, *stale_backend;
    uint64_t id, active_epoch, epoch_span, references, deadline, wake, retry_delay, revision,
        completed_actions;
    uint64_t healthy_since, restart_backoff, save_source_id, save_sequence;
    struct saved_checkpoint *checkpoint;
    uint32_t restart_attempts, error_source;
    struct scope_binding *binding;
    int error, health, save_result;
    enum scheduled scheduled;
    bool keyed, initialized, closed, retiring, settled, failed, slot, reserved, withdrawn,
        provisional, quiesce, alternate;
    bool ever_initialized, restarting, quiescent_failed, saving_state, grouped;
};

RB_HEAD(context_tree, scope_context);
RB_HEAD(scope_keys, scope_instance);
RB_HEAD(scope_epochs, scope_instance);
RB_HEAD(scope_backend_epochs, scope_instance);
RB_HEAD(scope_waits, scope_instance);

struct instance_queue {
    struct scope_instance *head, *tail;
};

struct retired_group {
    struct gb_worker_group *group;
    uint64_t epoch;
    struct retired_group *next;
};

struct retired_preparer_group {
    struct gb_model_service_group *group;
    uint64_t epoch;
    struct retired_preparer_group *next;
};

struct gb_scopes {
    const void *owner;
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_scope_catalog *active, *candidate;
    size_t catalogs;
    uint64_t next_catalog;
    uint64_t stage_retained;
    struct gb_scopes_options options;
    struct cache_request *cache;
    struct gb_worker_group *worker_group;
    struct retired_group *retired_groups;
    struct gb_model_service_group *preparer_group;
    struct retired_preparer_group *retired_preparer_groups;
    uint64_t worker_group_epoch, preparer_group_epoch, restarts;
    struct scope_context global, *contexts, *context_head, *context_tail, *stop_cursor;
    struct context_tree context_tree;
    struct scope_keys keys;
    struct scope_epochs epochs;
    struct scope_backend_epochs backend_epochs;
    struct scope_waits waits;
    struct instance_queue ready, starts;
    struct scope_waits start_tree;
    struct scope_instance *start_min;
    struct scope_instance *earliest;
    struct notice_link *notice_head, *notice_tail;
    uint64_t context_count, instance_count, references, starting, notice_count;
    size_t allocation;
    int retirement_error;
    uint64_t stop_started, last_quiesce_deadline;
    bool stopping, context_turn, start_turn, group_stopping, preparer_group_stopping;
    bool custom_share_group, custom_restart;
};

#endif
