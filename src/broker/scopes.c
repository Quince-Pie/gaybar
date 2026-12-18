#include "files.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "scopes_internal.h"
#include "system/paths.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static thread_local unsigned char scope_owner;
#include "scope_cache_private.h"
static int context_compare(const struct scope_context *a, const struct scope_context *b)
{
    return (a->id > b->id) - (a->id < b->id);
}
static int key_compare(const struct scope_instance *a, const struct scope_instance *b)
{
    if (a->context->id != b->context->id)
        return (a->context->id > b->context->id) - (a->context->id < b->context->id);
    uintptr_t x = (uintptr_t)a->binding, y = (uintptr_t)b->binding;
    return x == y ? (int)a->alternate - (int)b->alternate : (x > y) - (x < y);
}
static int epoch_compare(const struct scope_instance *a, const struct scope_instance *b)
{
    return (a->id > b->id) - (a->id < b->id);
}
static int backend_epoch_compare(const struct scope_instance *a, const struct scope_instance *b)
{
    return (a->active_epoch > b->active_epoch) - (a->active_epoch < b->active_epoch);
}
static int wait_compare(const struct scope_instance *a, const struct scope_instance *b)
{
    return a->wake == b->wake ? epoch_compare(a, b) : (a->wake > b->wake) - (a->wake < b->wake);
}
RB_GENERATE_STATIC(context_tree, scope_context, tree, context_compare)
RB_GENERATE_STATIC(scope_keys, scope_instance, key, key_compare)
RB_GENERATE_STATIC(scope_epochs, scope_instance, epoch, epoch_compare)
RB_GENERATE_STATIC(scope_backend_epochs, scope_instance, backend_epoch, backend_epoch_compare)
RB_GENERATE_STATIC(scope_waits, scope_instance, waiting, wait_compare)
static int owned(const struct gb_scopes *r)
{
    return !r ? -EINVAL : r->owner == &scope_owner ? 0 : -EXDEV;
}
static bool share_group_enabled(const struct gb_scopes *r, const struct gb_declarations *d)
{
    const struct gb_decl_runtime *rt = d ? gb_declarations_runtime(d) : nullptr;
    return r->custom_share_group || (rt && rt->share_worker_group);
}
static bool provider_group_eligible(const struct gb_decl_provider_plan *p)
{
    return p && p->limits.cpu_share == 0.0 && p->limits.address_bytes == 0 &&
           !(p->limits.capabilities & (GB_WASM_CAP_CALENDAR | GB_WASM_CAP_ENTROPY)) &&
           12ULL + (uint64_t)p->limits.input_bytes <= (16ULL << 20) &&
           p->limits.output_bytes <= (16u << 20);
}
static bool preparer_group_eligible(const struct gb_decl_provider_plan *p)
{
    return p && p->limits.model_bytes > 0 && p->limits.model_bytes <= (UINT64_C(256) << 20) &&
           p->limits.output_bytes >= 12 &&
           20ULL + (uint64_t)p->limits.output_bytes <= (16ULL << 20) + 20ULL;
}
#include "scope_catalog_private.h"
void gb_scope_budget_init(struct gb_scope_budget *b, struct gb_scope_limits limits)
{
    *b = (struct gb_scope_budget){.owner = &scope_owner, .limit = limits};
}
int gb_scope_budget_status(const struct gb_scope_budget *b, struct gb_scope_limits *out)
{
    if (!b || !out)
        return -EINVAL;
    if (b->owner != &scope_owner)
        return -EXDEV;
    *out = b->used;
    return 0;
}
static struct scope_context *context_find(const struct gb_scopes *r, uint64_t id)
{
    if (!id)
        return (struct scope_context *)&r->global;
    struct scope_context *n = RB_ROOT(&r->context_tree);
    while (n && n->id != id)
        n = id < n->id ? RB_LEFT(n, tree) : RB_RIGHT(n, tree);
    return n;
}
static struct scope_instance *instance_find(const struct gb_scopes *r, uint64_t id)
{
    struct scope_instance *n = RB_ROOT(&r->epochs);
    while (n && n->id != id)
        n = id < n->id ? RB_LEFT(n, epoch) : RB_RIGHT(n, epoch);
    return n;
}
static struct scope_instance *instance_by_backend(const struct gb_scopes *r, uint64_t first_epoch)
{
    struct scope_instance *n = RB_ROOT(&r->backend_epochs);
    while (n && n->active_epoch != first_epoch)
        n = first_epoch < n->active_epoch ? RB_LEFT(n, backend_epoch) : RB_RIGHT(n, backend_epoch);
    return n;
}
static struct scope_instance *instance_owner(const struct gb_scopes *r, uint64_t owner)
{
    struct scope_instance *n = RB_ROOT(&r->backend_epochs), *found = nullptr;
    while (n) {
        if (n->active_epoch <= owner) {
            found = n;
            n = RB_RIGHT(n, backend_epoch);
        } else
            n = RB_LEFT(n, backend_epoch);
    }
    return found && owner - found->active_epoch < 4 ? found : nullptr;
}

static void saved_release(struct saved_checkpoint *state)
{
    if (state && !--state->references) {
        gb_checkpoint_release(state->state);
        free(state);
    }
}
static void checkpoint_assign(struct saved_checkpoint **slot, struct saved_checkpoint *state)
{
    if (state && state->references++ == SIZE_MAX)
        abort();
    saved_release(*slot);
    *slot = state;
}
static int retain_named_checkpoint(struct scope_instance *n, struct gb_checkpoint *payload)
{
    struct gb_bytes key = provider_key(n->binding->group->declarations, n->binding->origin);
    size_t size;
    if (ckd_add(&size, sizeof(struct saved_checkpoint), key.length))
        return -EOVERFLOW;
    struct saved_checkpoint *cp = malloc(size);
    if (!cp)
        return -ENOMEM;
    *cp = (struct saved_checkpoint){.key_len = key.length, .state = payload, .references = 1};
    memcpy(cp->key, key.data, key.length);
    saved_release(n->checkpoint);
    n->checkpoint = cp;
    return 0;
}
static void free_context_checkpoints(struct scope_context *c)
{
    while (c->checkpoints) {
        struct saved_checkpoint *cp = c->checkpoints;
        c->checkpoints = cp->next;
        cp->next = nullptr;
        saved_release(cp);
    }
}
static struct saved_checkpoint *take_context_checkpoint(struct scope_context *c,
                                                        struct gb_bytes key)
{
    for (struct saved_checkpoint **at = &c->checkpoints; *at; at = &(*at)->next) {
        struct saved_checkpoint *cp = *at;
        if (cp->key_len == key.length && !memcmp(cp->key, key.data, key.length)) {
            *at = cp->next;
            cp->next = nullptr;
            return cp;
        }
    }
    return nullptr;
}
static void save_context_checkpoint(struct scope_context *c, struct saved_checkpoint *cp)
{
    struct saved_checkpoint *previous =
        take_context_checkpoint(c, (struct gb_bytes){cp->key, cp->key_len});
    saved_release(previous);
    if (cp->references++ == SIZE_MAX)
        abort();
    cp->next = c->checkpoints;
    c->checkpoints = cp;
}
static void notify(struct gb_scopes *r, struct notice_link *link, uint32_t changes)
{
    if (!link->changes) {
        link->previous = r->notice_tail;
        link->next = nullptr;
        if (r->notice_tail)
            r->notice_tail->next = link;
        else
            r->notice_head = link;
        r->notice_tail = link;
        ++r->notice_count;
    }
    link->changes |= changes;
}
static void context_queue(struct gb_scopes *r, struct scope_context *c)
{
    if (c->queued)
        return;
    c->queued = true;
    c->queue_previous = r->context_tail;
    c->queue_next = nullptr;
    if (r->context_tail)
        r->context_tail->queue_next = c;
    else
        r->context_head = c;
    r->context_tail = c;
}
static void context_unqueue(struct gb_scopes *r, struct scope_context *c)
{
    if (!c->queued)
        return;
    if (c->queue_previous)
        c->queue_previous->queue_next = c->queue_next;
    else
        r->context_head = c->queue_next;
    if (c->queue_next)
        c->queue_next->queue_previous = c->queue_previous;
    else
        r->context_tail = c->queue_previous;
    c->queued = false;
    c->queue_previous = c->queue_next = nullptr;
}
static void append_queue(struct instance_queue *queue, struct scope_instance *n)
{
    n->queue_previous = queue->tail;
    n->queue_next = nullptr;
    if (queue->tail)
        queue->tail->queue_next = n;
    else
        queue->head = n;
    queue->tail = n;
}
static void unlink_queue(struct instance_queue *queue, struct scope_instance *n)
{
    if (n->queue_previous)
        n->queue_previous->queue_next = n->queue_next;
    else
        queue->head = n->queue_next;
    if (n->queue_next)
        n->queue_next->queue_previous = n->queue_previous;
    else
        queue->tail = n->queue_previous;
}
static int start_compare(const struct scope_instance *a, const struct scope_instance *b)
{
    return a->deadline == b->deadline ? epoch_compare(a, b)
                                      : (a->deadline > b->deadline) - (a->deadline < b->deadline);
}
static struct scope_instance *first_start(const struct gb_scopes *r)
{
    struct scope_instance *list = r->starts.head, *tree = r->start_min;
    return !tree || (list && start_compare(list, tree) <= 0) ? list : tree;
}
static void unschedule(struct gb_scopes *r, struct scope_instance *n)
{
    if (n->scheduled == SCHEDULE_WAIT || n->scheduled == SCHEDULE_START_TREE) {
        bool waiting = n->scheduled == SCHEDULE_WAIT;
        struct scope_waits *tree = waiting ? &r->waits : &r->start_tree;
        struct scope_instance **first = waiting ? &r->earliest : &r->start_min;
        if (*first == n)
            *first = RB_NEXT(scope_waits, tree, n);
        (void)RB_REMOVE(scope_waits, tree, n);
    } else if (n->scheduled != SCHEDULE_NONE) {
        unlink_queue(n->scheduled == SCHEDULE_READY ? &r->ready : &r->starts, n);
    }
    n->scheduled = SCHEDULE_NONE;
}
static void enqueue(struct gb_scopes *r, struct scope_instance *n, enum scheduled q)
{
    if (n->scheduled == q || (n->scheduled == SCHEDULE_START_TREE && q == SCHEDULE_START))
        return;
    unschedule(r, n);
    n->scheduled = q;
    /* Starts normally arrive in deadline order and append in constant time.
     * Earlier deadlines own the same intrusive tree links as sleeping nodes. */
    if (q == SCHEDULE_START && r->starts.tail && start_compare(n, r->starts.tail) < 0) {
        if (start_compare(n, r->starts.head) < 0) {
            n->queue_previous = nullptr;
            n->queue_next = r->starts.head;
            r->starts.head->queue_previous = n;
            r->starts.head = n;
            return;
        }
        n->wake = n->deadline;
        if (RB_INSERT(scope_waits, &r->start_tree, n))
            abort();
        if (!r->start_min || wait_compare(n, r->start_min) < 0)
            r->start_min = n;
        n->scheduled = SCHEDULE_START_TREE;
    } else {
        append_queue(q == SCHEDULE_READY ? &r->ready : &r->starts, n);
    }
}
static void wake_instance(void *owner, uint64_t first_epoch)
{
    struct gb_scopes *r = owner;
    struct scope_instance *n = instance_by_backend(r, first_epoch);
    if (n && !n->closed)
        enqueue(r, n, SCHEDULE_READY);
}
static void wait_at(struct gb_scopes *r, struct scope_instance *n, uint64_t when)
{
    unschedule(r, n);
    n->wake = when;
    if (RB_INSERT(scope_waits, &r->waits, n))
        abort();
    n->scheduled = SCHEDULE_WAIT;
    if (!r->earliest || wait_compare(n, r->earliest) < 0)
        r->earliest = n;
}
static bool reserve_instance_budget(struct gb_scopes *r, struct scope_instance *n)
{
    if (n->reserved)
        return true;
    const struct gb_decl_provider_plan *p = instance_plan(n);
    struct gb_scope_budget *b = r->options.budget;
    uint64_t wasm = (uint64_t)p->limits.memory_pages * 65536;
    if (b->used.instances >= b->limit.instances || b->used.service_bytes > b->limit.service_bytes ||
        p->service_bytes > b->limit.service_bytes - b->used.service_bytes ||
        b->used.wasm_bytes > b->limit.wasm_bytes || wasm > b->limit.wasm_bytes - b->used.wasm_bytes)
        return false;
    ++b->used.instances;
    b->used.service_bytes += p->service_bytes;
    b->used.wasm_bytes += wasm;
    n->reserved = true;
    return true;
}
static void unreserve(struct gb_scopes *r, struct scope_instance *n)
{
    if (!n->reserved)
        return;
    const struct gb_decl_provider_plan *p = instance_plan(n);
    --r->options.budget->used.instances;
    r->options.budget->used.service_bytes -= p->service_bytes;
    r->options.budget->used.wasm_bytes -= (uint64_t)p->limits.memory_pages * 65536;
    n->reserved = false;
}
static void remove_key(struct gb_scopes *r, struct scope_instance *n)
{
    if (!n->keyed)
        return;
    struct scope_context *c = n->context;
    (void)RB_REMOVE(scope_keys, &r->keys, n);
    if (counted(n)) {
        --c->current;
        c->starting -= !n->settled;
        c->failures -= n->failed;
        c->retiring -= n->retiring;
        c->eager_present -= eager(r, n->binding);
    }
    n->keyed = false;
    n->settled = true;
    notify(r, &c->notice, GB_SCOPE_CONTEXT);
    if (c->seed_blocker == n) {
        c->seed_blocker = nullptr;
        if (c->live && !c->error && c->cursor < c->eager_count)
            context_queue(r, c);
    }
}
static int retire_instance(struct gb_scopes *r, struct scope_instance *n, bool graceful)
{
    graceful |= n->quiesce;
    if (n->retiring && n->closed && n->scheduled == SCHEDULE_WAIT && n->retry_delay)
        return 0;
    if (!n->retiring) {
        uint64_t stop = r->stop_started;
        if (graceful && !stop) {
            int error = gb_sys_monotonic(&stop);
            if (error)
                return error;
        }
        unschedule(r, n);
        n->restarting = false;
        n->save_source_id = 0;
        n->deadline = stop;
        if (graceful && n->initialized && n->backend) {
            uint64_t grace = instance_plan(n)->limits.shutdown_grace_ns;
            if (grace) {
                uint64_t end;
                if (ckd_add(&end, n->deadline, grace) || end == UINT64_MAX)
                    end = UINT64_MAX - 1;
                if (end > r->last_quiesce_deadline)
                    r->last_quiesce_deadline = end;
            }
        }
        if (n->checkpoint && n->context->live && !r->stopping && !n->provisional)
            save_context_checkpoint(n->context, n->checkpoint);
        n->retiring = true;
        if (n->saving_state) {
            n->saving_state = false;
            n->save_result = -ECANCELED;
            notify(r, &n->notice, GB_SCOPE_CHECKPOINT);
        }
        if (counted(n))
            ++n->context->retiring;
        notify(r, &n->notice, GB_SCOPE_RETIRING);
        notify(r, &n->context->notice, GB_SCOPE_CONTEXT);
    }
    if (n->backend) {
        int result = graceful ? gb_configured_graceful_stop(n->backend, n->deadline)
                              : gb_configured_stop(n->backend);
        if (result < 0)
            return result;
    } else {
        if (!n->closed)
            notify(r, &n->notice, GB_SCOPE_CLOSED);
        n->closed = true;
        unreserve(r, n);
    }
    if (n->closed)
        remove_key(r, n);
    enqueue(r, n, SCHEDULE_READY);
    return 0;
}
static void context_maybe_free(struct gb_scopes *r, struct scope_context *c)
{
    if (!c->id || c->live || c->nodes || c->queued || c->notice.changes)
        return;
    free_context_checkpoints(c);
    if (r->stop_cursor == c)
        r->stop_cursor = c->all_next;
    if (c->all_previous)
        c->all_previous->all_next = c->all_next;
    else
        r->contexts = c->all_next;
    if (c->all_next)
        c->all_next->all_previous = c->all_previous;
    (void)RB_REMOVE(context_tree, &r->context_tree, c);
    --r->context_count;
    r->allocation -= sizeof(*c);
    free_sized(c, sizeof(*c));
}
static int free_instance(struct gb_scopes *r, struct scope_instance *n)
{
    if (!n->retiring || !n->closed || n->references || n->notice.changes)
        return 0;
    int result = gb_configured_destroy(&n->backend);
    if (result < 0)
        return result;
    result = gb_configured_destroy(&n->stale_backend);
    if (result < 0)
        return result;
    saved_release(n->checkpoint);
    unschedule(r, n);
    remove_key(r, n);
    unreserve(r, n);
    (void)RB_REMOVE(scope_epochs, &r->epochs, n);
    (void)RB_REMOVE(scope_backend_epochs, &r->backend_epochs, n);
    struct scope_context *c = n->context;
    if (c->retire_cursor == n)
        c->retire_cursor = n->scope_next;
    if (n->scope_previous)
        n->scope_previous->scope_next = n->scope_next;
    else
        c->head = n->scope_next;
    if (n->scope_next)
        n->scope_next->scope_previous = n->scope_previous;
    --c->nodes;
    --r->instance_count;
    r->allocation -= sizeof(*n);
    release_binding(r, n->binding);
    free_sized(n, sizeof(*n));
    context_maybe_free(r, c);
    return 1;
}
static void count_active(struct gb_scopes *r, struct scope_instance *n)
{
    if (!counted(n))
        return;
    struct scope_context *c = n->context;
    ++c->current;
    c->starting += !n->settled;
    c->retiring += n->retiring;
    c->failures += n->failed;
    c->eager_present += eager(r, n->binding);
}
static struct scope_instance *find_reload_predecessor(struct gb_scopes *r, struct scope_context *c,
                                                      struct scope_binding *binding, bool alternate)
{
    if (alternate) {
        struct scope_instance primary_key = {.context = c, .binding = binding, .alternate = false};
        struct scope_instance *p = RB_FIND(scope_keys, &r->keys, &primary_key);
        if (p && p->initialized && !p->retiring && !p->closed && !p->failed && !p->provisional &&
            p->backend)
            return p;
    }
    struct gb_bytes target_name = provider_key(binding->group->declarations, binding->origin);
    for (struct scope_instance *p = c->head; p; p = p->scope_next) {
        if (!p->keyed || p->provisional || p->retiring || p->closed || p->failed ||
            !p->initialized || !p->backend)
            continue;
        struct gb_bytes pname = provider_key(p->binding->group->declarations, p->binding->origin);
        if (pname.length == target_name.length &&
            !memcmp(pname.data, target_name.data, pname.length))
            return p;
    }
    return nullptr;
}

static int begin_save(struct gb_scopes *r, struct scope_instance *n)
{
    if (n->saving_state)
        return 0;
    if (n->save_sequence == UINT64_MAX)
        return -EOVERFLOW;
    int result = gb_configured_save_begin(n->backend);
    if (!result) {
        ++n->save_sequence;
        n->save_result = -EINPROGRESS;
        n->saving_state = true;
        enqueue(r, n, SCHEDULE_READY);
    }
    return result;
}
static int make_instance(struct gb_scopes *r, struct scope_context *c,
                         struct scope_binding *binding, bool provisional,
                         struct scope_instance **out)
{
    struct scope_instance key = {.context = c, .binding = binding};
    struct scope_instance *n = RB_FIND(scope_keys, &r->keys, &key);
    if (provisional && ((!n && binding->active != GB_SCHEMA_NONE) ||
                        (r->candidate->files && n && !n->provisional &&
                         (n->failed || n->retiring || n->closed ||
                          (n->initialized && !files_match(r->candidate, n)))))) {
        key.alternate = true;
        n = RB_FIND(scope_keys, &r->keys, &key);
    }
    if (n) {
        *out = n;
        if (n->retiring || n->withdrawn)
            return -EAGAIN;
        if (!provisional && n->provisional) {
            n->provisional = false;
            gb_configured_activate(n->backend);
            enqueue(r, n, SCHEDULE_READY);
            count_active(r, n);
            notify(r, &c->notice, GB_SCOPE_CONTEXT);
        }
        return 0;
    }
    const struct gb_decl_provider_plan *p =
        gb_declarations_provider_plan(binding->group->declarations, binding->origin);
    struct gb_scope_budget *b = r->options.budget;
    uint64_t wasm = (uint64_t)p->limits.memory_pages * 65536;
    if (r->allocation > r->options.metadata_bytes ||
        sizeof(*n) > r->options.metadata_bytes - r->allocation ||
        b->used.instances >= b->limit.instances || b->used.service_bytes > b->limit.service_bytes ||
        p->service_bytes > b->limit.service_bytes - b->used.service_bytes ||
        b->used.wasm_bytes > b->limit.wasm_bytes || wasm > b->limit.wasm_bytes - b->used.wasm_bytes)
        return -ENOSPC;
    uint64_t now, deadline;
    int result = gb_sys_monotonic(&now);
    uint64_t timeout = p->limits.startup_timeout_ns ? p->limits.startup_timeout_ns
                                                    : r->options.admission_timeout_ns;
    if (result < 0 || ckd_add(&deadline, now, timeout))
        return result < 0 ? result : -EOVERFLOW;
    n = calloc(1, sizeof(*n));
    if (!n)
        return -ENOMEM;
    uint64_t span = 4 + (uint64_t)p->grant_count;
    uint64_t id;
    result = gb_epoch_reserve(r->options.epochs, span, &id);
    if (result < 0) {
        free(n);
        return result;
    }
    *n = (struct scope_instance){.notice.kind = NOTICE_INSTANCE,
                                 .context = c,
                                 .id = id,
                                 .active_epoch = id,
                                 .epoch_span = span,
                                 .binding = binding,
                                 .deadline = deadline,
                                 .error_source = GB_SCHEMA_NONE,
                                 .keyed = true,
                                 .provisional = provisional,
                                 .alternate = key.alternate,
                                 .reserved = true};
    if (provisional) {
        struct scope_instance *pred = find_reload_predecessor(r, c, binding, key.alternate);
        if (pred) {
            result = begin_save(r, pred);
            if (result < 0) {
                free(n);
                return result;
            }
            n->save_source_id = pred->id;
        }
    } else {
        struct gb_bytes pname = provider_key(binding->group->declarations, binding->origin);
        n->checkpoint = take_context_checkpoint(c, pname);
    }
    if (RB_INSERT(scope_keys, &r->keys, n) || RB_INSERT(scope_epochs, &r->epochs, n) ||
        RB_INSERT(scope_backend_epochs, &r->backend_epochs, n))
        abort();
    n->scope_next = c->head;
    if (c->head)
        c->head->scope_previous = n;
    c->head = n;
    ++c->nodes;
    ++binding->group->references;
    count_active(r, n);
    ++r->instance_count;
    r->allocation += sizeof(*n);
    ++b->used.instances;
    b->used.service_bytes += p->service_bytes;
    b->used.wasm_bytes += wasm;
    enqueue(r, n, SCHEDULE_START);
    notify(r, &n->notice, GB_SCOPE_CREATED);
    notify(r, &c->notice, GB_SCOPE_CONTEXT);
    *out = n;
    return 0;
}
static int initialize_context(struct gb_scopes *r, struct scope_context *c,
                              enum gb_provider_scope kind, uint64_t id)
{
    *c = (struct scope_context){.notice.kind = NOTICE_CONTEXT,
                                .id = id,
                                .kind = kind,
                                .live = true,
                                .error_provider = GB_SCHEMA_NONE};
    int result = gb_declarations_provider_bucket(r->active->declarations, kind, GB_START_EAGER,
                                                 &c->eager, &c->eager_count);
    if (result < 0)
        return result;
    c->all_next = r->contexts;
    if (r->contexts)
        r->contexts->all_previous = c;
    r->contexts = c;
    if (c->eager_count)
        context_queue(r, c);
    notify(r, &c->notice, GB_SCOPE_CREATED | GB_SCOPE_CONTEXT);
    return 0;
}
int gb_scopes_create(struct gb_scopes **out, struct gb_reactor *reactor,
                     struct gb_services *services, const struct gb_declarations *d,
                     const struct gb_scopes_options *options)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !services || !d || !options || !options->epochs || !options->budget ||
        !options->starting_limit || !options->admission_timeout_ns ||
        options->metadata_bytes < sizeof(struct gb_scopes))
        return -EINVAL;
    if (options->budget->owner != &scope_owner)
        return -EXDEV;
    struct gb_scopes *r = calloc(1, sizeof(*r));
    if (!r)
        return -ENOMEM;
    r->owner = &scope_owner;
    r->reactor = reactor;
    r->services = services;
    r->options = *options;
    const struct gb_decl_runtime *init_rt = gb_declarations_runtime(d);
    r->custom_share_group =
        options->share_worker_group && !(init_rt && init_rt->share_worker_group);
    bool has_opt_restart = options->restart.disabled || options->restart.restart_uninitialized ||
                           options->restart.max_attempts || options->restart.initial_backoff_ns ||
                           options->restart.max_backoff_ns || options->restart.window_ns;
    r->custom_restart =
        has_opt_restart &&
        (!init_rt || options->restart.disabled != init_rt->restart.disabled ||
         options->restart.restart_uninitialized != init_rt->restart.restart_uninitialized ||
         options->restart.max_attempts != init_rt->restart.max_attempts ||
         options->restart.initial_backoff_ns != init_rt->restart.initial_backoff_ns ||
         options->restart.max_backoff_ns != init_rt->restart.max_backoff_ns ||
         options->restart.window_ns != init_rt->restart.window_ns);
    if (!r->options.restart.disabled) {
        if (!r->options.restart.max_attempts)
            r->options.restart.max_attempts = 3;
        if (!r->options.restart.initial_backoff_ns)
            r->options.restart.initial_backoff_ns = 1'000'000'000;
        if (!r->options.restart.max_backoff_ns)
            r->options.restart.max_backoff_ns = 8'000'000'000;
        if (r->options.restart.max_backoff_ns < r->options.restart.initial_backoff_ns)
            r->options.restart.max_backoff_ns = r->options.restart.initial_backoff_ns;
        if (!r->options.restart.window_ns)
            r->options.restart.window_ns = 60'000'000'000;
    }
    r->allocation = sizeof(*r);
    int *destinations[] = {&r->options.backend.config_directory,
                           &r->options.backend.bundle_directory,
                           &r->options.backend.cache_directory};
    const int inputs[] = {options->backend.config_directory, options->backend.bundle_directory,
                          options->backend.cache_directory};
    for (unsigned i = 0; i < 3; ++i)
        *destinations[i] = -1;
    for (unsigned i = 0; i < 3; ++i)
        if (inputs[i] >= 0) {
            *destinations[i] = fcntl(inputs[i], F_DUPFD_CLOEXEC, 3);
            if (*destinations[i] < 0) {
                int error = -errno;
                for (unsigned j = 0; j < i; ++j)
                    if (*destinations[j] >= 0)
                        (void)close(*destinations[j]);
                free(r);
                return error;
            }
        }
    int built = make_catalog(r, (struct gb_declarations *)d, &r->active);
    if (built) {
        for (unsigned i = 0; i < 3; ++i)
            if (*destinations[i] >= 0)
                (void)close(*destinations[i]);
        free(r);
        return built;
    }
    if (initialize_context(r, &r->global, GB_SCOPE_GLOBAL, 0))
        abort();
    *out = r;
    return 0;
}
int gb_scopes_set_config_directory(struct gb_scopes *r, int directory)
{
    int result = owned(r);
    if (result < 0)
        return result;
    if (r->stopping)
        return -ESHUTDOWN;
    if (directory < -1)
        return -EBADF;
    int copy = -1;
    if (directory >= 0) {
        copy = fcntl(directory, F_DUPFD_CLOEXEC, 3);
        if (copy < 0)
            return -errno;
    }
    if (r->options.backend.config_directory >= 0)
        (void)close(r->options.backend.config_directory);
    r->options.backend.config_directory = copy;
    return 0;
}
static void withdraw(struct gb_scopes *r, struct scope_instance *n, bool quiesce)
{
    if (!n->withdrawn) {
        n->withdrawn = true;
        n->quiesce = quiesce;
        enqueue(r, n, SCHEDULE_READY);
    }
}
bool gb_scopes_stage_unchanged(struct gb_scopes *r)
{
    struct gb_scope_catalog *g = r->candidate;
    if (!g || !g->files ||
        share_group_enabled(r, g->declarations) !=
            share_group_enabled(r, r->active->declarations) ||
        !gb_declarations_same_live_values(g->declarations, r->active->declarations))
        return false;
    uint64_t retained = 0;
    struct scope_instance *n;
    RB_FOREACH(n, scope_epochs, &r->epochs)
    {
        if (counted(n) &&
            (!n->initialized || n->retiring || n->closed || n->error || !files_match(g, n)))
            return false;
        retained += counted(n);
    }
    r->stage_retained = retained;
    g->lineage = r->active->lineage;
    return true;
}
int gb_scopes_publish(struct gb_scopes *r, struct gb_scope_catalog *catalog,
                      struct gb_scope_change *change)
{
    int error = owned(r);
    if (error || !catalog || catalog != r->candidate || r->stopping)
        return error ? error : !catalog ? -EINVAL : r->stopping ? -ESHUTDOWN : -ESTALE;
    /* Preflight every candidate lease before transferring a binding or retiring a
     * predecessor. A caller may attempt publication before processing notices. */
    struct scope_instance *candidate;
    RB_FOREACH(candidate, scope_epochs, &r->epochs)
    {
        if (!candidate->provisional || !candidate->references || candidate->withdrawn ||
            !candidate->context->live)
            continue;
        if (candidate->error)
            return candidate->error;
        if (candidate->closed || candidate->retiring)
            return -ESHUTDOWN;
        if (!candidate->initialized)
            return -EAGAIN;
    }
    struct gb_scope_catalog *old = r->active;
    struct gb_scope_change counts = {};
    if (old->lineage == catalog->lineage) {
        for (struct scope_context *c = r->contexts; c; c = c->all_next) {
            uint32_t count;
            if (gb_declarations_provider_bucket(catalog->declarations, c->kind, GB_START_EAGER,
                                                &c->eager, &count) ||
                count != c->eager_count)
                abort();
        }
        r->active = catalog;
        r->candidate = nullptr;
        catalog->files = nullptr;
        if (change)
            *change = (struct gb_scope_change){.retained = r->stage_retained};
        gb_scope_catalog_release(&old);
        return 0;
    }
    for (struct scope_context *c = r->contexts; c; c = c->all_next)
        for (struct scope_instance *n = c->head; n; n = n->scope_next) {
            if (!n->alternate || n->withdrawn || !n->keyed)
                continue;
            if (!n->references) {
                withdraw(r, n, false);
                continue;
            }
            struct scope_instance key = {.context = c, .binding = n->binding};
            struct scope_instance *previous = RB_FIND(scope_keys, &r->keys, &key);
            if (previous) {
                counts.retired += !previous->withdrawn;
                remove_key(r, previous);
                withdraw(r, previous, true);
            }
            (void)RB_REMOVE(scope_keys, &r->keys, n);
            n->alternate = false;
            if (RB_INSERT(scope_keys, &r->keys, n))
                abort();
        }
    for (uint32_t i = 0; i < old->count; ++i)
        old->bindings[i]->active = GB_SCHEMA_NONE;
    for (uint32_t i = 0; i < catalog->count; ++i)
        catalog->bindings[i]->active = i;
    r->active = catalog;
    r->candidate = nullptr;
    catalog->files = nullptr;
    for (struct scope_context *c = r->contexts; c; c = c->all_next) {
        c->current = c->starting = c->retiring = c->failures = c->eager_present = 0;
        c->seed_blocker = nullptr;
        c->cursor = 0;
        c->error = 0;
        c->error_provider = GB_SCHEMA_NONE;
        if (gb_declarations_provider_bucket(catalog->declarations, c->kind, GB_START_EAGER,
                                            &c->eager, &c->eager_count))
            abort();
        for (struct scope_instance *n = c->head; n; n = n->scope_next) {
            if (n->binding->active == GB_SCHEMA_NONE || (n->provisional && !n->references)) {
                counts.retired += n->keyed && !n->withdrawn && !n->provisional;
                withdraw(r, n, !n->provisional);
            } else if (!n->withdrawn) {
                counts.started += n->keyed && n->provisional;
                counts.retained += n->keyed && !n->provisional && !n->retiring;
                if (n->provisional) {
                    gb_configured_activate(n->backend);
                    enqueue(r, n, SCHEDULE_READY);
                }
                n->provisional = false;
                count_active(r, n);
            }
        }
        if (c->live && c->eager_count)
            context_queue(r, c);
        notify(r, &c->notice, GB_SCOPE_CONTEXT);
    }
    gb_scope_catalog_release(&old);
    if (change)
        *change = counts;
    return 0;
}
int gb_scopes_discard(struct gb_scopes *r, struct gb_scope_catalog *catalog)
{
    int error = owned(r);
    if (error || !catalog || catalog != r->candidate)
        return error ? error : !catalog ? -EINVAL : -ESTALE;
    for (struct scope_context *c = r->contexts; c; c = c->all_next)
        for (struct scope_instance *n = c->head; n; n = n->scope_next)
            if (n->provisional)
                withdraw(r, n, false);
    catalog->files = nullptr;
    gb_scope_catalog_release(&r->candidate);
    return 0;
}
int gb_scopes_context_open(struct gb_scopes *r, enum gb_provider_scope kind, uint64_t *out)
{
    int result = owned(r);
    if (result < 0 || !out || (kind != GB_SCOPE_OUTPUT && kind != GB_SCOPE_SEAT))
        return result < 0 ? result : -EINVAL;
    if (r->stopping)
        return -ESHUTDOWN;
    if (r->allocation > r->options.metadata_bytes ||
        sizeof(struct scope_context) > r->options.metadata_bytes - r->allocation)
        return -ENOSPC;
    struct scope_context *c = malloc(sizeof(*c));
    if (!c)
        return -ENOMEM;
    uint64_t id;
    if ((result = gb_epoch_reserve(r->options.epochs, 1, &id)) < 0) {
        free(c);
        return result;
    }
    if (initialize_context(r, c, kind, id))
        abort();
    if (RB_INSERT(context_tree, &r->context_tree, c))
        abort();
    ++r->context_count;
    r->allocation += sizeof(*c);
    *out = id;
    return 0;
}
static void close_context(struct gb_scopes *r, struct scope_context *c)
{
    if (!c->live)
        return;
    c->live = false;
    c->retire_cursor = c->head;
    context_queue(r, c);
    notify(r, &c->notice, GB_SCOPE_CONTEXT | GB_SCOPE_RETIRING);
}
int gb_scopes_context_close(struct gb_scopes *r, uint64_t id)
{
    int result = owned(r);
    if (result < 0 || !id)
        return result < 0 ? result : -EINVAL;
    struct scope_context *c = context_find(r, id);
    if (!c)
        return -ESTALE;
    close_context(r, c);
    return 0;
}
int gb_scopes_context_status(const struct gb_scopes *r, uint64_t id,
                             struct gb_scope_context_status *out)
{
    int result = owned(r);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    struct scope_context *c = context_find(r, id);
    if (!c)
        return -ESTALE;
    *out = (struct gb_scope_context_status){.kind = c->kind,
                                            .seeding_remaining = c->eager_count - c->cursor,
                                            .error_provider = c->error_provider,
                                            .instances = c->current,
                                            .starting = c->starting,
                                            .retiring = c->retiring,
                                            .failures = c->failures,
                                            .error = c->error,
                                            .live = c->live && !r->stopping,
                                            .ready = c->live && !r->stopping && !c->error &&
                                                     c->cursor == c->eager_count &&
                                                     c->eager_present == c->eager_count &&
                                                     !c->starting && !c->retiring && !c->failures};
    return 0;
}
int gb_scopes_acquire_from(struct gb_scopes *r, const struct gb_scope_catalog *catalog,
                           uint32_t provider, struct gb_scope_contexts contexts,
                           struct gb_scope_lease *lease)
{
    int result = owned(r);
    if (result < 0 || !lease || lease->registry || lease->instance)
        return result < 0 ? result : -EINVAL;
    if (r->stopping)
        return -ESHUTDOWN;
    if (r->references == UINT64_MAX)
        return -EOVERFLOW;
    if (!catalog || catalog->registry != r ||
        (catalog != r->candidate && catalog->lineage != r->active->lineage))
        return -ESTALE;
    const struct gb_decl_provider *p = gb_declarations_provider(catalog->declarations, provider);
    if (!p)
        return -EINVAL;
    uint64_t id = p->scope == GB_SCOPE_GLOBAL   ? 0
                  : p->scope == GB_SCOPE_OUTPUT ? contexts.output
                                                : contexts.seat;
    struct scope_context *c = context_find(r, id);
    if (!c)
        return -ESTALE;
    if (c->kind != p->scope)
        return -EXDEV;
    if (!c->live)
        return -ESHUTDOWN;
    if (c->error && catalog != r->candidate)
        return c->error;
    struct scope_instance *n;
    if ((result = make_instance(r, c, catalog->bindings[provider], catalog == r->candidate, &n)) <
        0)
        return result;
    if (n->references == UINT64_MAX || r->references == UINT64_MAX)
        return -EOVERFLOW;
    ++n->references;
    ++r->references;
    *lease = (struct gb_scope_lease){r, n->id};
    return 0;
}
int gb_scopes_acquire(struct gb_scopes *r, uint32_t provider, struct gb_scope_contexts contexts,
                      struct gb_scope_lease *lease)
{
    return gb_scopes_acquire_from(r, gb_scopes_current(r), provider, contexts, lease);
}
static int from_lease(const struct gb_scope_lease *lease, struct scope_instance **out)
{
    if (!lease || !lease->registry || !lease->instance)
        return -EINVAL;
    int result = owned(lease->registry);
    if (result < 0)
        return result;
    *out = instance_find(lease->registry, lease->instance);
    return *out && (*out)->references ? 0 : -ESTALE;
}
bool gb_scopes_stage_matches(const struct gb_scope_catalog *catalog,
                             const struct gb_scope_lease *lease)
{
    struct scope_instance *n;
    return catalog && !from_lease(lease, &n) &&
           (n->provisional || !catalog->files || files_match(catalog, n));
}
int gb_scopes_stage_resident(struct gb_scopes *r, uint64_t *cursor, struct gb_scope_lease *out)
{
    if (!r || !r->candidate || !cursor || !out)
        return -EINVAL;
    if (*cursor == UINT64_MAX)
        return 0;
    struct scope_instance key = {.id = *cursor + 1};
    struct scope_instance *n = RB_NFIND(scope_epochs, &r->epochs, &key);
    for (; n; n = RB_NEXT(scope_epochs, &r->epochs, n)) {
        *cursor = n->id;
        if (!counted(n) || n->retiring || n->withdrawn || !n->context->live)
            continue;
        const struct gb_scope_catalog *g = r->candidate;
        uint32_t i = gb_declarations_find_provider(
            g->declarations, provider_key(n->binding->group->declarations, n->binding->origin));
        const struct gb_decl_provider *p = gb_declarations_provider(g->declarations, i);
        if (!p || p->scope != n->context->kind)
            continue;
        int error = gb_scopes_acquire_from(
            r, g, i, (struct gb_scope_contexts){n->context->id, n->context->id}, out);
        return error ? error : 1;
    }
    return 0;
}
int gb_scopes_release(struct gb_scope_lease *lease)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0)
        return result;
    struct gb_scopes *r = lease->registry;
    --n->references;
    --r->references;
    *lease = (struct gb_scope_lease){};
    if (n->retiring && n->closed)
        enqueue(r, n, SCHEDULE_READY);
    return 0;
}
int gb_scopes_retire(const struct gb_scope_lease *lease)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0 || n->saving_state)
        return result < 0 ? result : -EAGAIN;
    return retire_instance(lease->registry, n, false);
}
int gb_scopes_checkpoint(const struct gb_scope_lease *lease, uint64_t *sequence)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0 || !sequence)
        return result < 0 ? result : -EINVAL;
    struct gb_scopes *r = lease->registry;
    if (r->stopping || !n->context->live || n->retiring || n->closed || n->withdrawn ||
        !n->initialized || !n->backend)
        return -ESHUTDOWN;
    if (n->provisional)
        return -EAGAIN;
    result = begin_save(r, n);
    if (!result)
        *sequence = n->save_sequence;
    return result;
}
int gb_scopes_checkpoint_status(const struct gb_scope_lease *lease, uint64_t sequence)
{
    struct scope_instance *n;
    int r = from_lease(lease, &n);
    if (r < 0)
        return r;
    return !sequence || n->save_sequence != sequence ? -ESTALE : n->save_result;
}
int gb_scopes_worker_group_pidfd(const struct gb_scopes *r, int *pidfd)
{
    int result = owned(r);
    if (result < 0 || !pidfd)
        return result < 0 ? result : -EINVAL;
    return r->worker_group ? gb_worker_group_pidfd(r->worker_group, pidfd) : -ENOENT;
}
static void fill_instance_status(const struct scope_instance *n, struct gb_configured_status *out)
{
    uint32_t fallback =
        gb_declarations_provider(n->binding->group->declarations, n->binding->origin)->source;
    *out = (struct gb_configured_status){
        .provider_epoch = n->active_epoch + 1,
        .error = n->error,
        .error_source = n->error_source != GB_SCHEMA_NONE ? n->error_source : fallback,
        .closing = n->retiring,
        .closed = n->closed && !n->restarting};
}
static bool replacing_incompatible(const struct scope_instance *n,
                                   const struct gb_configured_status *status)
{
    return status->restore_rejected && n->checkpoint && !n->retiring && !n->withdrawn &&
           n->context->live;
}
static int instance_status(const struct scope_instance *n, struct gb_configured_status *out)
{
    if (n->backend) {
        int r = gb_configured_status(n->backend, out);
        if (r || !replacing_incompatible(n, out))
            return r;
    }
    fill_instance_status(n, out);
    return 0;
}
int gb_scopes_instance_status(const struct gb_scope_lease *lease, struct gb_configured_status *out)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    return instance_status(n, out);
}
int gb_scopes_status_by_id(const struct gb_scopes *r, uint64_t instance,
                           struct gb_configured_status *out)
{
    int result = owned(r);
    if (result < 0 || !out || !instance)
        return result < 0 ? result : -EINVAL;
    const struct scope_instance *n = instance_find(r, instance);
    if (!n)
        return -ESTALE;
    return instance_status(n, out);
}
static int instance_diagnostic(const struct scope_instance *n, struct gb_wasm_error *error)
{
    if (n->backend) {
        int result = gb_configured_diagnostic(n->backend, error);
        if (result != -ENODATA || !n->stale_backend)
            return result;
    }
    return n->stale_backend ? gb_configured_diagnostic(n->stale_backend, error) : -ENODATA;
}
int gb_scopes_diagnostic(const struct gb_scope_lease *lease, struct gb_wasm_error *error)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0 || !error)
        return result < 0 ? result : -EINVAL;
    return instance_diagnostic(n, error);
}
int gb_scopes_diagnostic_by_id(const struct gb_scopes *r, uint64_t instance,
                               struct gb_wasm_error *error)
{
    int result = owned(r);
    if (result < 0 || !error || !instance)
        return result < 0 ? result : -EINVAL;
    const struct scope_instance *n = instance_find(r, instance);
    if (!n)
        return -ESTALE;
    return instance_diagnostic(n, error);
}
int gb_scopes_model(const struct gb_scope_lease *lease, struct gb_bytes name, struct gb_model **out,
                    bool *stale)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result < 0 || !out || !stale)
        return result < 0 ? result : -EINVAL;
    *out = nullptr;
    if (n->backend) {
        result = gb_configured_get_model(n->backend, name, out);
        if (!result) {
            *stale = n->retiring || n->withdrawn || !n->context->live ||
                     lease->registry->stopping || !n->initialized || n->health || n->restarting;
            return 0;
        }
        if (result != -ENOENT)
            return result;
    }
    if (n->stale_backend) {
        result = gb_configured_get_model(n->stale_backend, name, out);
        if (!result)
            *stale = true;
        return result;
    }
    return -ENOENT;
}
int gb_scopes_capture_model(const struct gb_scope_lease *lease, struct gb_bytes name,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription, struct gb_model **model,
                            bool *stale, struct gb_pacing_capture *capture)
{
    struct scope_instance *n;
    int r = from_lease(lease, &n);
    if (r || !model || !stale)
        return r ? r : -EINVAL;
    *model = nullptr;
    if (!n->backend)
        return -ENOENT;
    r = gb_configured_capture_model(n->backend, name, output, subscription, model, capture);
    if (!r)
        *stale = n->retiring || n->withdrawn || !n->context->live || lease->registry->stopping ||
                 !n->initialized || n->health;
    return r;
}
int gb_scopes_action_submit_borrowed(const struct gb_scope_lease *lease, uint64_t expected_epoch,
                                     const struct gb_action *action, struct gb_scope_action *out)
{
    struct scope_instance *n;
    int result = from_lease(lease, &n);
    if (result || !action || !out || !action->image.data || out->lifetime.registry ||
        out->lifetime.instance || out->handle.epoch || out->handle.operation)
        return result ? result : -EINVAL;
    uintptr_t target = (uintptr_t)out, source = (uintptr_t)action->image.data;
    if (target >= source ? target - source < action->image.length : source - target < sizeof(*out))
        return -EINVAL;
    struct gb_scopes *r = lease->registry;
    if (r->stopping || !n->context->live || n->retiring || n->closed || n->withdrawn ||
        n->provisional || n->restarting)
        return -ESHUTDOWN;
    if (expected_epoch != n->active_epoch + 1)
        return -ESTALE;
    if (n->references == UINT64_MAX || r->references == UINT64_MAX)
        return -EOVERFLOW;
    if (!n->backend)
        return -EAGAIN;
    struct gb_action_handle handle;
    result = gb_configured_action_submit_borrowed(n->backend, expected_epoch, action, &handle);
    if (result)
        return result;
    ++n->references;
    ++r->references;
    *out = (struct gb_scope_action){.lifetime = {r, n->id}, .handle = handle};
    enqueue(r, n, SCHEDULE_READY);
    return 0;
}
int gb_scopes_action_status(const struct gb_scope_action *action, struct gb_action_result *out)
{
    struct scope_instance *n;
    int result = from_lease(action ? &action->lifetime : nullptr, &n);
    if (result || !out)
        return result ? result : -EINVAL;
    return n->backend ? gb_configured_action_status(n->backend, action->handle, out) : -ESTALE;
}
int gb_scopes_action_submit_from(struct gb_scopes *r, const struct gb_scope_catalog *catalog,
                                 uint32_t provider, uint64_t epoch, const struct gb_action *action,
                                 struct gb_scope_action *out)
{
    int error = owned(r);
    if (error)
        return error;
    struct scope_instance *n = epoch ? instance_by_backend(r, epoch - 1) : nullptr;
    if (!catalog || catalog == r->candidate || catalog->registry != r ||
        provider >= catalog->count || !n || n->binding != catalog->bindings[provider] ||
        n->withdrawn || n->binding->active == GB_SCHEMA_NONE)
        return -ESTALE;
    struct gb_scope_lease borrowed = {r, n->id};
    return gb_scopes_action_submit_borrowed(&borrowed, epoch, action, out);
}
int gb_scopes_action_submit_epoch(struct gb_scopes *r, uint32_t provider, uint64_t epoch,
                                  const struct gb_action *action, struct gb_scope_action *out)
{
    return gb_scopes_action_submit_from(r, gb_scopes_current(r), provider, epoch, action, out);
}
int gb_scopes_action_release(struct gb_scope_action *action)
{
    struct scope_instance *n;
    int result = from_lease(action ? &action->lifetime : nullptr, &n);
    if (result)
        return result;
    result = n->backend ? gb_configured_action_release(n->backend, action->handle) : -ESTALE;
    if (result)
        return result;
    struct gb_scopes *r = action->lifetime.registry;
    --n->references;
    --r->references;
    *action = (struct gb_scope_action){};
    if (n->retiring && n->closed)
        enqueue(r, n, SCHEDULE_READY);
    return 0;
}
int gb_scopes_action_next(struct gb_scopes *r, uint64_t instance, struct gb_action_handle *handle,
                          struct gb_action_result *result)
{
    int error = owned(r);
    if (error || !handle || !result)
        return error ? error : -EINVAL;
    struct scope_instance *n = instance_find(r, instance);
    if (!n)
        return -ESTALE;
    return n->backend ? gb_configured_action_next(n->backend, handle, result) : 0;
}
int gb_scopes_dispatch(struct gb_scopes *r, const struct gb_io_event *event)
{
    int result = owned(r);
    if (result < 0 || !event)
        return result < 0 ? result : -EINVAL;
    if (r->worker_group && event->owner == r->worker_group_epoch) {
        result = gb_event_dispatch(event);
        if (!result)
            (void)gb_worker_group_progress(r->worker_group);
        return result;
    }
    for (struct retired_group *rg = r->retired_groups; rg; rg = rg->next) {
        if (event->owner == rg->epoch) {
            result = gb_event_dispatch(event);
            if (!result)
                (void)gb_worker_group_progress(rg->group);
            return result;
        }
    }
    if (r->preparer_group && event->owner == r->preparer_group_epoch) {
        result = gb_event_dispatch(event);
        if (!result)
            (void)gb_model_service_group_progress(r->preparer_group);
        return result;
    }
    for (struct retired_preparer_group *pg = r->retired_preparer_groups; pg; pg = pg->next) {
        if (event->owner == pg->epoch) {
            result = gb_event_dispatch(event);
            if (!result)
                (void)gb_model_service_group_progress(pg->group);
            return result;
        }
    }
    struct scope_instance *n = instance_owner(r, event->owner);
    if (!n)
        return -ENOENT;
    result = gb_event_dispatch(event);
    if (!result)
        enqueue(r, n, SCHEDULE_READY);
    return result;
}
int gb_scopes_deliver(struct gb_scopes *r, const struct gb_service_result *event)
{
    int result = owned(r);
    if (result < 0 || !event)
        return result < 0 ? result : -EINVAL;
    struct scope_instance *n = instance_owner(r, event->owner);
    if (!n || event->owner != n->active_epoch + 1)
        return -ENOENT;
    if (!n->backend)
        return -EPROTO;
    if ((r->stopping || !n->context->live || n->withdrawn) &&
        (result = retire_instance(r, n,
                                  r->stopping && (n->context->live || n->context->exit_drain))) < 0)
        return result;
    result = gb_configured_deliver(n->backend, event);
    if (!result)
        enqueue(r, n, SCHEDULE_READY);
    return result;
}
static int step_context(struct gb_scopes *r)
{
    struct scope_context *c = r->context_head;
    context_unqueue(r, c);
    if (r->stopping)
        close_context(r, c);
    if (!c->live) {
        struct scope_instance *n = c->retire_cursor;
        if (n) {
            c->retire_cursor = n->scope_next;
            int result = retire_instance(r, n, c->exit_drain);
            if (result < 0) {
                enqueue(r, n, SCHEDULE_READY);
                context_queue(r, c);
                return result;
            }
        }
        if (c->retire_cursor)
            context_queue(r, c);
        else {
            context_unqueue(r, c);
            notify(r, &c->notice, GB_SCOPE_CONTEXT | GB_SCOPE_CLOSED);
            context_maybe_free(r, c);
        }
    } else if (!c->error && c->cursor < c->eager_count) {
        uint32_t provider = c->eager[c->cursor];
        struct scope_instance *n;
        int result = make_instance(r, c, r->active->bindings[provider], false, &n);
        if (result == -EAGAIN)
            c->seed_blocker = n;
        else if (result < 0) {
            c->error = result;
            c->error_provider = provider;
            notify(r, &c->notice, GB_SCOPE_CONTEXT | GB_SCOPE_HEALTH);
        } else {
            ++c->cursor;
            notify(r, &c->notice, GB_SCOPE_CONTEXT);
            if (c->cursor < c->eager_count)
                context_queue(r, c);
        }
    }
    return 0;
}
static bool replacing_disk(void *owner, uint64_t first_epoch, const struct gb_file_stamp *file,
                           struct gb_disk_predecessor *out)
{
    struct gb_scopes *r = owner;
    struct scope_instance *requester = instance_by_backend(r, first_epoch);
    const struct gb_scope_catalog *g = r->candidate;
    if (!requester || !requester->provisional || requester->withdrawn || !g)
        return false;
    /* Search only after an exclusive-lock conflict. A removed/redefined binding
     * is retired on publication in every context. A resource-only replacement
     * retires the primary key in precisely the alternate's own context. */
    struct scope_instance *n;
    RB_FOREACH(n, scope_epochs, &r->epochs)
    {
        if (!counted(n) || n->retiring || n->withdrawn || !n->initialized ||
            !gb_configured_writable_disk(n->backend, file, out))
            continue;
        uint32_t i = gb_declarations_find_provider(
            g->declarations, provider_key(n->binding->group->declarations, n->binding->origin));
        if (i == GB_SCHEMA_NONE || g->bindings[i] != n->binding ||
            (requester->alternate && requester->binding == n->binding &&
             requester->context == n->context))
            return true;
    }
    return false;
}
static void reap_retired_groups(struct gb_scopes *r)
{
    struct retired_group **pp = &r->retired_groups;
    while (*pp) {
        struct retired_group *rg = *pp;
        (void)gb_worker_group_progress(rg->group);
        uint32_t members = 0;
        bool closed = false;
        (void)gb_worker_group_status(rg->group, &members, nullptr, &closed, nullptr);
        if (closed && !members && !gb_worker_group_destroy(&rg->group)) {
            *pp = rg->next;
            free_sized(rg, sizeof(*rg));
        } else {
            pp = &rg->next;
        }
    }
    struct retired_preparer_group **pq = &r->retired_preparer_groups;
    while (*pq) {
        struct retired_preparer_group *pg = *pq;
        (void)gb_model_service_group_progress(pg->group);
        uint32_t members = 0;
        bool closed = false;
        (void)gb_model_service_group_status(pg->group, &members, nullptr, &closed, nullptr);
        if (closed && !members && !gb_model_service_group_destroy(&pg->group)) {
            *pq = pg->next;
            free_sized(pg, sizeof(*pg));
        } else {
            pq = &pg->next;
        }
    }
}
static void apply_restart_table(const struct gb_config *cfg, uint32_t table_id,
                                struct gb_scope_restart_policy *p)
{
    uint32_t id = 0;
    struct gb_config_value v = {};
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("enabled"), &id) == 0 &&
        gb_config_get(cfg, id, &v) == 0 && v.kind == GB_CONFIG_BOOL)
        p->disabled = !v.bits;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("disabled"), &id) == 0 &&
        gb_config_get(cfg, id, &v) == 0 && v.kind == GB_CONFIG_BOOL)
        p->disabled = v.bits != 0;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("restart_uninitialized"), &id) == 0 &&
        gb_config_get(cfg, id, &v) == 0 && v.kind == GB_CONFIG_BOOL)
        p->restart_uninitialized = v.bits != 0;
    uint64_t n = 0;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("max_attempts"), &id) == 0 &&
        gb_config_u64(cfg, id, &n) == 0 && n > 0 && n <= UINT32_MAX)
        p->max_attempts = (uint32_t)n;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("initial_backoff"), &id) == 0 &&
        gb_config_duration_ns(cfg, id, &n) == 0 && n > 0)
        p->initial_backoff_ns = n;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("max_backoff"), &id) == 0 &&
        gb_config_duration_ns(cfg, id, &n) == 0 && n > 0)
        p->max_backoff_ns = n;
    if (gb_config_find(cfg, table_id, GB_BYTES_LITERAL("window"), &id) == 0 &&
        gb_config_duration_ns(cfg, id, &n) == 0 && n > 0)
        p->window_ns = n;
}

static struct gb_scope_restart_policy instance_restart_policy(const struct gb_scopes *r,
                                                              const struct scope_instance *n)
{
    const struct gb_declarations *d = n->binding->group->declarations;
    const struct gb_declarations *cur_d =
        (r->active && r->active->declarations) ? r->active->declarations : d;
    uint32_t cur_idx = n->binding->origin;
    if (cur_d != d && cur_d && d) {
        uint32_t found = gb_declarations_find_provider(cur_d, provider_key(d, n->binding->origin));
        if (found != GB_SCHEMA_NONE)
            cur_idx = found;
        else
            cur_d = d;
    }
    struct gb_scope_restart_policy p =
        r->custom_restart ? r->options.restart : (struct gb_scope_restart_policy){};
    if (!r->custom_restart && cur_d) {
        const struct gb_decl_provider_plan *plan = gb_declarations_provider_plan(cur_d, cur_idx);
        if (plan) {
            p.disabled = plan->restart.disabled;
            p.restart_uninitialized = plan->restart.restart_uninitialized;
            p.max_attempts = plan->restart.max_attempts;
            p.initial_backoff_ns = plan->restart.initial_backoff_ns;
            p.max_backoff_ns = plan->restart.max_backoff_ns;
            p.window_ns = plan->restart.window_ns;
        }
    } else if (cur_d) {
        const struct gb_config *cfg = gb_declarations_input(cur_d);
        uint32_t rt_node = 0, rt_restart = 0;
        if (cfg && gb_config_find(cfg, 0, GB_BYTES_LITERAL("runtime"), &rt_node) == 0 &&
            gb_config_find(cfg, rt_node, GB_BYTES_LITERAL("restart"), &rt_restart) == 0)
            apply_restart_table(cfg, rt_restart, &p);
        const struct gb_decl_provider *prov = gb_declarations_provider(cur_d, cur_idx);
        uint32_t rtid = 0;
        if (cfg && prov &&
            gb_config_find(cfg, prov->source, GB_BYTES_LITERAL("restart"), &rtid) == 0)
            apply_restart_table(cfg, rtid, &p);
    }
    if (!p.max_attempts)
        p.max_attempts = 3;
    if (!p.initial_backoff_ns)
        p.initial_backoff_ns = 1'000'000'000;
    if (!p.max_backoff_ns)
        p.max_backoff_ns = 8'000'000'000;
    if (p.max_backoff_ns < p.initial_backoff_ns)
        p.max_backoff_ns = p.initial_backoff_ns;
    if (!p.window_ns)
        p.window_ns = 60'000'000'000;
    return p;
}

int gb_scopes_restart_policy_by_id(const struct gb_scopes *r, uint64_t instance,
                                   struct gb_scope_restart_policy *policy)
{
    int result = owned(r);
    if (result < 0 || !policy || !instance)
        return result < 0 ? result : -EINVAL;
    const struct scope_instance *n = instance_find(r, instance);
    if (!n)
        return -ESTALE;
    *policy = instance_restart_policy(r, n);
    return 0;
}

static int ensure_worker_group(struct gb_scopes *r, const struct gb_declarations *d,
                               const struct gb_decl_provider_plan *p, uint64_t now)
{
    reap_retired_groups(r);
    if (!share_group_enabled(r, d) || !provider_group_eligible(p))
        return 0;
    if (r->worker_group) {
        bool ready = false, closed = false;
        int err = 0;
        uint32_t members = 0;
        (void)gb_worker_group_status(r->worker_group, &members, &ready, &closed, &err);
        if (!closed && !err)
            return 0;
        if (closed && !members) {
            (void)gb_worker_group_destroy(&r->worker_group);
            r->worker_group_epoch = 0;
            r->group_stopping = false;
        } else {
            struct retired_group *rg = calloc(1, sizeof(*rg));
            if (!rg)
                return -ENOMEM;
            rg->group = r->worker_group;
            rg->epoch = r->worker_group_epoch;
            rg->next = r->retired_groups;
            r->retired_groups = rg;
            r->worker_group = nullptr;
            r->worker_group_epoch = 0;
            r->group_stopping = false;
        }
    }
    uint64_t g_epoch, deadline;
    int res = gb_epoch_reserve(r->options.epochs, 1, &g_epoch);
    if (res < 0)
        return res;
    if (ckd_add(&deadline, now, r->options.admission_timeout_ns))
        deadline = UINT64_MAX - 1;
    res = gb_worker_group_create(&r->worker_group, r->reactor, g_epoch, r->options.backend.worker,
                                 16 << 20, 16 << 20, deadline);
    if (res < 0 && !r->worker_group)
        return res;
    r->worker_group_epoch = g_epoch;
    r->group_stopping = false;
    return 0;
}

static int ensure_preparer_group(struct gb_scopes *r, const struct gb_declarations *d,
                                 const struct gb_decl_provider_plan *p, uint64_t now)
{
    reap_retired_groups(r);
    if (!share_group_enabled(r, d) || !preparer_group_eligible(p))
        return 0;
    if (r->preparer_group) {
        bool ready = false, closed = false;
        int err = 0;
        uint32_t members = 0;
        (void)gb_model_service_group_status(r->preparer_group, &members, &ready, &closed, &err);
        if (!closed && !err)
            return 0;
        if (closed && !members) {
            (void)gb_model_service_group_destroy(&r->preparer_group);
            r->preparer_group_epoch = 0;
            r->preparer_group_stopping = false;
        } else {
            struct retired_preparer_group *pg = calloc(1, sizeof(*pg));
            if (!pg)
                return -ENOMEM;
            pg->group = r->preparer_group;
            pg->epoch = r->preparer_group_epoch;
            pg->next = r->retired_preparer_groups;
            r->retired_preparer_groups = pg;
            r->preparer_group = nullptr;
            r->preparer_group_epoch = 0;
            r->preparer_group_stopping = false;
        }
    }
    uint64_t g_epoch, deadline;
    int res = gb_epoch_reserve(r->options.epochs, 1, &g_epoch);
    if (res < 0)
        return res;
    if (ckd_add(&deadline, now, r->options.admission_timeout_ns))
        deadline = UINT64_MAX - 1;
    struct gb_preparer_limits host_limits = {
        .artifact_bytes = UINT64_C(256) << 20,
        .max_input_bytes = (16u << 20) + 20u,
        .max_output_bytes = 12u,
    };
    res = gb_model_service_group_create(&r->preparer_group, r->reactor, g_epoch,
                                        r->options.backend.preparer, &host_limits, deadline);
    if (res < 0 && !r->preparer_group)
        return res;
    r->preparer_group_epoch = g_epoch;
    r->preparer_group_stopping = false;
    return 0;
}

static int rebind_backend_epoch(struct gb_scopes *r, struct scope_instance *n)
{
    uint64_t next_epoch;
    int res = gb_epoch_reserve(r->options.epochs, n->epoch_span, &next_epoch);
    if (res < 0)
        return res;
    (void)RB_REMOVE(scope_backend_epochs, &r->backend_epochs, n);
    n->active_epoch = next_epoch;
    if (RB_INSERT(scope_backend_epochs, &r->backend_epochs, n))
        abort();
    return 0;
}

static int step_instance(struct gb_scopes *r, struct scope_instance *n, uint64_t now)
{
    unschedule(r, n);
    if ((r->stopping || !n->context->live || n->withdrawn) && !n->retiring) {
        int result =
            retire_instance(r, n, r->stopping && (n->context->live || n->context->exit_drain));
        if (result < 0)
            return result;
        unschedule(r, n);
    }
    if (n->save_source_id && !n->backend && !n->closed && !n->retiring) {
        struct scope_instance *pred = instance_find(r, n->save_source_id);
        if (!pred || pred->closed || pred->retiring || pred->failed || !pred->saving_state) {
            n->error = -ECANCELED;
        } else if (now < n->deadline) {
            enqueue(r, pred, SCHEDULE_READY);
            wait_at(r, n, n->deadline);
            return 0;
        } else
            n->error = -ETIMEDOUT;
        n->save_source_id = 0;
    }
    if (n->restarting && !n->backend && !n->retiring) {
        if (now < n->wake) {
            wait_at(r, n, n->wake);
            return 0;
        }
        const struct gb_decl_provider_plan *p = instance_plan(n);
        uint64_t timeout = p->limits.startup_timeout_ns ? p->limits.startup_timeout_ns
                                                        : r->options.admission_timeout_ns;
        if (!reserve_instance_budget(r, n)) {
            n->error = -ENOSPC;
            n->restarting = false;
            n->closed = true;
            n->quiescent_failed = true;
            notify(r, &n->notice, GB_SCOPE_CLOSED | GB_SCOPE_HEALTH);
        } else if (rebind_backend_epoch(r, n) < 0) {
            n->error = -EOVERFLOW;
            n->restarting = false;
            n->closed = true;
            n->quiescent_failed = true;
            unreserve(r, n);
            notify(r, &n->notice, GB_SCOPE_CLOSED | GB_SCOPE_HEALTH);
        } else {
            if (ckd_add(&n->deadline, now, timeout))
                n->deadline = UINT64_MAX - 1;
            n->restarting = false;
            n->closed = false;
            n->initialized = false;
            n->error = 0;
            n->error_source = GB_SCHEMA_NONE;
            ++r->restarts;
        }
    }
    if (!n->backend && !n->closed && !n->retiring) {
        if (!n->error && now >= n->deadline)
            n->error = -ETIMEDOUT;
        if (!n->error && r->options.user_cache && r->options.backend.cache_directory < 0) {
            int cache = prepare_cache(r);
            if (cache == -EINPROGRESS) {
                enqueue(r, n, SCHEDULE_START);
                return 0;
            }
            n->error = cache;
        }
        if (!n->error) {
            const struct gb_declarations *decl = n->binding->group->declarations;
            const struct gb_decl_provider_plan *p = instance_plan(n);
            (void)ensure_worker_group(r, decl, p, now);
            (void)ensure_preparer_group(r, decl, p, now);
            struct gb_configured_options options = r->options.backend;
            options.defer_effects = n->provisional;
            options.replacing_disk = n->provisional ? replacing_disk : nullptr;
            if (n->provisional && r->candidate && r->candidate->files) {
                uint32_t i = gb_declarations_find_provider(r->candidate->declarations,
                                                           provider_key(decl, n->binding->origin));
                options.expected_files =
                    gb_file_scan_provider(r->candidate->files, i, &options.expected_file_count);
                if (!options.expected_files)
                    return -EPROTO;
            }
            bool groupable =
                share_group_enabled(r, decl) && r->worker_group && provider_group_eligible(p);
            bool prep_groupable =
                share_group_enabled(r, decl) && r->preparer_group && preparer_group_eligible(p);
            n->grouped = groupable;
            options.worker_group = groupable ? r->worker_group : nullptr;
            options.preparer_group = prep_groupable ? r->preparer_group : nullptr;
            options.has_restore = n->checkpoint != nullptr;
            options.restore_state =
                gb_checkpoint_bytes(n->checkpoint ? n->checkpoint->state : nullptr);
            options.epochs = r->options.epochs;
            options.first_epoch = n->active_epoch;
            options.wake = wake_instance;
            options.wake_owner = r;
            options.deadline_ns = n->deadline;
            ++r->starting;
            n->slot = true;
            int result =
                gb_configured_start(&n->backend, r->reactor, r->services,
                                    n->binding->group->declarations, n->binding->origin, &options);
            if (result < 0)
                n->error = result;
        }
        if (!n->backend) {
            n->closed = true;
            notify(r, &n->notice, GB_SCOPE_CLOSED);
        }
    }
    struct gb_configured_status status = {
        .error = n->error, .error_source = n->error_source, .closed = n->closed};
    if (n->backend) {
        int result = gb_configured_progress(n->backend);
        if (result < 0)
            return result;
        if ((result = gb_configured_status(n->backend, &status)) < 0)
            return result;
        if (n->saving_state) {
            struct gb_checkpoint *saved = nullptr;
            int sr = gb_configured_save_poll(n->backend, &saved);
            if (sr != 0) {
                n->saving_state = false;
                if (sr > 0) {
                    int kept = retain_named_checkpoint(n, saved);
                    if (kept < 0) {
                        gb_checkpoint_release(saved);
                        sr = kept;
                    }
                }
                n->save_result = sr > 0 ? 0 : sr;
                notify(r, &n->notice, GB_SCOPE_CHECKPOINT);
                for (struct scope_instance *w = n->context->head; w; w = w->scope_next) {
                    if (w->save_source_id == n->id) {
                        if (sr > 0)
                            checkpoint_assign(&w->checkpoint, n->checkpoint);
                        else if (sr != -ENOTSUP)
                            w->error = sr;
                        w->save_source_id = 0;
                        enqueue(r, w, SCHEDULE_START);
                    }
                }
            }
        }
    }
    bool retry_restore = !r->stopping && replacing_incompatible(n, &status);
    if (retry_restore && !status.closed) {
        /* The lease is still being admitted while the rejected backend drains. */
        status.error = 0;
        status.module.provider.reported_error = 0;
        status.initialized = false;
    }
    if (retry_restore && status.closed) {
        /* Incompatible checkpoint rejected before ordinary events: discard the
         * checkpoint and start a fresh INIT backend under the same scope lease. */
        struct gb_bytes pkey = provider_key(n->binding->group->declarations, n->binding->origin);
        fprintf(stderr,
                "gaybar: provider '%.*s' rejected saved state (%d); starting fresh instance\n",
                (int)pkey.length, (const char *)pkey.data, status.error);
        if (n->slot) {
            n->slot = false;
            --r->starting;
        }
        if (!gb_configured_destroy(&n->backend) && rebind_backend_epoch(r, n) == 0) {
            checkpoint_assign(&n->checkpoint, nullptr);
            const struct gb_decl_provider_plan *p = instance_plan(n);
            uint64_t timeout = p->limits.startup_timeout_ns ? p->limits.startup_timeout_ns
                                                            : r->options.admission_timeout_ns;
            if (ckd_add(&n->deadline, now, timeout))
                n->deadline = UINT64_MAX - 1;
            n->closed = false;
            n->initialized = false;
            n->error = 0;
            n->error_source = GB_SCHEMA_NONE;
            enqueue(r, n, SCHEDULE_START);
            return 0;
        }
    }
    struct scope_context *c = n->context;
    uint32_t changes = 0;
    if (!n->initialized && status.initialized) {
        changes |= GB_SCOPE_INITIALIZED;
        n->ever_initialized = true;
        n->healthy_since = now;
        if (n->failed) {
            n->failed = false;
            if (counted(n))
                --c->failures;
            changes |= GB_SCOPE_HEALTH;
            notify(r, &c->notice, GB_SCOPE_CONTEXT | GB_SCOPE_HEALTH);
        }
    }
    n->initialized = status.initialized;
    int health = status.error ? status.error : status.module.provider.reported_error;
    if (health != n->health || status.error != n->error)
        changes |= GB_SCOPE_HEALTH;
    n->health = health;
    n->error = status.error;
    n->error_source = status.error_source;
    if (status.module.provider.revision != n->revision) {
        n->revision = status.module.provider.revision;
        changes |= GB_SCOPE_MODEL;
        if (n->stale_backend && status.module.provider.tables)
            (void)gb_configured_destroy(&n->stale_backend);
    }
    if (status.module.provider.completed_actions != n->completed_actions) {
        n->completed_actions = status.module.provider.completed_actions;
        changes |= GB_SCOPE_ACTION;
    }
    bool became_closed = !n->closed && status.closed;
    n->closed = status.closed;
    if (!n->settled && (n->initialized || n->error || n->closed || n->retiring)) {
        n->settled = true;
        if (counted(n))
            --c->starting;
        notify(r, &c->notice, GB_SCOPE_CONTEXT);
    }
    if (!n->failed && n->error) {
        n->failed = true;
        if (counted(n))
            ++c->failures;
        notify(r, &c->notice, GB_SCOPE_CONTEXT | GB_SCOPE_HEALTH);
    }
    if (n->slot && (n->initialized || n->closed)) {
        n->slot = false;
        --r->starting;
    }
    if (n->closed && !n->restarting) {
        struct gb_scope_restart_policy rp = instance_restart_policy(r, n);
        bool eligible_restart = !n->retiring && !n->withdrawn && !r->stopping && n->context->live &&
                                !n->provisional && n->error != 0 && !rp.disabled &&
                                (n->ever_initialized || rp.restart_uninitialized);
        if (eligible_restart) {
            struct gb_bytes pkey =
                provider_key(n->binding->group->declarations, n->binding->origin);
            struct gb_wasm_error werr = {};
            bool has_diag = instance_diagnostic(n, &werr) == 0 && werr.detail[0] != '\0';
            if (n->healthy_since && now >= n->healthy_since &&
                now - n->healthy_since >= rp.window_ns) {
                n->restart_attempts = 0;
                n->restart_backoff = 0;
            }
            n->healthy_since = 0;
            if (n->restart_attempts < rp.max_attempts) {
                ++n->restart_attempts;
                uint64_t delay =
                    n->restart_backoff ? n->restart_backoff * 2 : rp.initial_backoff_ns;
                if (delay < n->restart_backoff || delay > rp.max_backoff_ns)
                    delay = rp.max_backoff_ns;
                n->restart_backoff = delay;
                fprintf(stderr,
                        "gaybar: provider '%.*s' failed (%d%s%s); scheduling restart %u/%u in "
                        "%llums\n",
                        (int)pkey.length, (const char *)pkey.data, n->error, has_diag ? ": " : "",
                        has_diag ? werr.detail : "", n->restart_attempts, rp.max_attempts,
                        (unsigned long long)(delay / 1'000'000ULL));
                if (n->backend) {
                    (void)gb_configured_destroy(&n->stale_backend);
                    n->stale_backend = n->backend;
                    n->backend = nullptr;
                }
                n->restarting = true;
                n->closed = false;
                n->initialized = false;
                uint64_t wake_ns;
                if (ckd_add(&wake_ns, now, delay) || wake_ns == UINT64_MAX)
                    wake_ns = UINT64_MAX - 1;
                wait_at(r, n, wake_ns);
                if (changes)
                    notify(r, &n->notice, changes);
                return 0;
            }
            if (!n->quiescent_failed) {
                fprintf(stderr,
                        "gaybar: provider '%.*s' exhausted restart budget (%u/%u attempts, error "
                        "%d%s%s); retaining stale model\n",
                        (int)pkey.length, (const char *)pkey.data, n->restart_attempts,
                        rp.max_attempts, n->error, has_diag ? ": " : "",
                        has_diag ? werr.detail : "");
                n->quiescent_failed = true;
            }
        }
        if (became_closed)
            changes |= GB_SCOPE_CLOSED;
        unreserve(r, n);
        if (n->retiring)
            remove_key(r, n);
    }
    if (changes)
        notify(r, &n->notice, changes);
    int freed = free_instance(r, n);
    if (freed > 0)
        return 0;
    if (freed < 0) {
        r->retirement_error = freed;
        n->retry_delay = n->retry_delay
                             ? (n->retry_delay < 64'000'000 ? n->retry_delay * 2 : n->retry_delay)
                             : 1'000'000;
        wait_at(r, n, now > UINT64_MAX - n->retry_delay ? UINT64_MAX : now + n->retry_delay);
        return 0;
    }
    if (!n->closed && n->backend) {
        uint64_t when;
        int result = gb_configured_wait_deadline(n->backend, UINT64_MAX, &when);
        if (result < 0)
            return result;
        if (!when || when <= now)
            enqueue(r, n, SCHEDULE_READY);
        else if (when != UINT64_MAX)
            wait_at(r, n, when);
    }
    return 0;
}
int gb_scopes_progress(struct gb_scopes *r, uint32_t steps)
{
    int result = owned(r);
    if (result < 0 || !steps)
        return result < 0 ? result : -EINVAL;
    uint64_t now;
    if ((result = gb_sys_monotonic(&now)) < 0)
        return result;
    reap_retired_groups(r);
    if (r->worker_group) {
        (void)gb_worker_group_progress(r->worker_group);
        uint32_t members = 0;
        bool g_closed = false;
        (void)gb_worker_group_status(r->worker_group, &members, nullptr, &g_closed, nullptr);
        if (r->stopping && !r->instance_count && !members && !g_closed && !r->group_stopping) {
            uint64_t end = now < UINT64_MAX - 5'000'000'000 ? now + 5'000'000'000 : UINT64_MAX - 1;
            if (!gb_worker_group_stop(r->worker_group, end))
                r->group_stopping = true;
        }
        if (g_closed && !members) {
            (void)gb_worker_group_destroy(&r->worker_group);
            r->worker_group_epoch = 0;
            r->group_stopping = false;
        }
    }
    if (r->preparer_group) {
        (void)gb_model_service_group_progress(r->preparer_group);
        uint32_t members = 0;
        bool p_closed = false;
        (void)gb_model_service_group_status(r->preparer_group, &members, nullptr, &p_closed,
                                            nullptr);
        if (r->stopping && !r->instance_count && !members && !p_closed &&
            !r->preparer_group_stopping) {
            uint64_t end = now < UINT64_MAX - 5'000'000'000 ? now + 5'000'000'000 : UINT64_MAX - 1;
            if (!gb_model_service_group_stop(r->preparer_group, end))
                r->preparer_group_stopping = true;
        }
        if (p_closed && !members) {
            (void)gb_model_service_group_destroy(&r->preparer_group);
            r->preparer_group_epoch = 0;
            r->preparer_group_stopping = false;
        }
    }
    for (uint32_t i = 0; i < steps; ++i) {
        if (r->earliest && r->earliest->wake <= now)
            enqueue(r, r->earliest, SCHEDULE_READY);
        bool blocked = cache_pending(r) || r->starting >= r->options.starting_limit;
        struct scope_instance *next_start = first_start(r);
        bool can_start = next_start && (!blocked || next_start->deadline <= now);
        if ((r->stop_cursor || r->context_head) &&
            (r->context_turn || (!r->ready.head && !can_start))) {
            if (r->stop_cursor) {
                struct scope_context *c = r->stop_cursor;
                r->stop_cursor = c->all_next;
                if (c->live)
                    c->exit_drain = true;
                close_context(r, c);
            } else if ((result = step_context(r)) < 0)
                return result;
            r->context_turn = false;
        } else if (r->ready.head && (!can_start || !r->start_turn)) {
            struct scope_instance *n = r->ready.head;
            if ((result = step_instance(r, n, now)) < 0) {
                enqueue(r, n, SCHEDULE_READY);
                return result;
            }
            r->start_turn = true;
            r->context_turn = true;
        } else if (can_start) {
            struct scope_instance *n = next_start;
            if ((result = step_instance(r, n, now)) < 0) {
                enqueue(r, n, SCHEDULE_READY);
                return result;
            }
            r->start_turn = false;
            r->context_turn = true;
        } else
            break;
    }
    return release_unused_cache_request(r, now);
}
static bool runnable(const struct gb_scopes *r)
{
    return r->stop_cursor || r->context_head || r->ready.head ||
           (!cache_pending(r) && r->starting < r->options.starting_limit &&
            (r->starts.head || r->start_min)) ||
           (r->stopping && !r->instance_count &&
            ((r->worker_group && !r->group_stopping) ||
             (r->preparer_group && !r->preparer_group_stopping)));
}
int gb_scopes_wait_deadline(const struct gb_scopes *r, uint64_t upper, uint64_t *out)
{
    int result = owned(r);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    *out = runnable(r) ? 0 : r->earliest && r->earliest->wake < upper ? r->earliest->wake : upper;
    if (*out) {
        struct scope_instance *first = first_start(r);
        if (first && first->deadline < *out)
            *out = first->deadline;
    }
    if (r->cache && r->cache->cancel_retry_at && r->cache->cancel_retry_at < *out)
        *out = r->cache->cancel_retry_at;
    return 0;
}
int gb_scopes_next(struct gb_scopes *r, struct gb_scope_notice *out)
{
    int result = owned(r);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    struct notice_link *link = r->notice_head;
    if (!link)
        return 0;
    r->notice_head = link->next;
    if (r->notice_head)
        r->notice_head->previous = nullptr;
    else
        r->notice_tail = nullptr;
    --r->notice_count;
    *out = (struct gb_scope_notice){.changes = link->changes, .provider = GB_SCHEMA_NONE};
    link->changes = 0;
    link->previous = link->next = nullptr;
    if (link->kind == NOTICE_CONTEXT) {
        struct scope_context *c = (void *)link;
        out->context = c->id;
        out->error = c->error;
        out->provider = c->error_provider;
        out->scope = c->kind;
        out->retiring = !c->live;
        out->closed = !c->live && !c->nodes;
        context_maybe_free(r, c);
    } else {
        struct scope_instance *n = (void *)link;
        out->instance = n->id;
        out->context = n->context->id;
        out->provider =
            n->binding->active != GB_SCHEMA_NONE ? n->binding->active : n->binding->origin;
        out->scope = n->context->kind;
        out->revision = n->revision;
        out->error = n->health;
        out->initialized = n->initialized;
        out->retiring = n->retiring;
        out->closed = n->closed;
        if (n->retiring && n->closed && !n->references)
            enqueue(r, n, SCHEDULE_READY);
    }
    return 1;
}
int gb_scopes_status(const struct gb_scopes *r, struct gb_scopes_status *out)
{
    int result = owned(r);
    if (result < 0 || !out)
        return result < 0 ? result : -EINVAL;
    uint32_t grouped = 0;
    if (r->worker_group)
        (void)gb_worker_group_status(r->worker_group, &grouped, nullptr, nullptr, nullptr);
    *out = (struct gb_scopes_status){
        .contexts = r->context_count,
        .instances = r->instance_count,
        .leases = r->references,
        .starting = r->starting,
        .notices = r->notice_count,
        .allocation = r->allocation,
        .retirement_error = r->retirement_error,
        .last_quiesce_deadline = r->last_quiesce_deadline,
        .stopping = r->stopping,
        .runnable = runnable(r),
        .restarts = r->restarts,
        .grouped_workers = grouped,
        .closed = r->stopping && !r->instance_count && !r->context_count && !r->notice_count &&
                  !r->context_head && !r->stop_cursor && !r->worker_group && !r->retired_groups &&
                  !r->preparer_group && !r->retired_preparer_groups && !r->cache};
    return 0;
}
int gb_scopes_stop(struct gb_scopes *r)
{
    int result = owned(r);
    if (result < 0)
        return result;
    if (!r->stopping) {
        if (r->candidate && (result = gb_scopes_discard(r, r->candidate)))
            return result;
        result = gb_sys_monotonic(&r->stop_started);
        if (result)
            return result;
        r->stopping = true;
        r->stop_cursor = r->contexts;
    }
    return 0;
}
int gb_scopes_destroy(struct gb_scopes **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_scopes *r = *handle;
    if (!r)
        return 0;
    struct gb_scopes_status status;
    int result = gb_scopes_status(r, &status);
    if (result < 0)
        return result;
    if (!status.closed || r->candidate || r->catalogs != 1 || r->active->references != 1)
        return -EBUSY;
    int descriptors[] = {r->options.backend.config_directory, r->options.backend.bundle_directory,
                         r->options.backend.cache_directory};
    for (unsigned i = 0; i < 3; ++i)
        if (descriptors[i] >= 0 && close(descriptors[i]) < 0 && !result)
            result = -errno;
    free_context_checkpoints(&r->global);
    gb_scope_catalog_release(&r->active);
    free_sized(r, sizeof(*r));
    *handle = nullptr;
    return result;
}
