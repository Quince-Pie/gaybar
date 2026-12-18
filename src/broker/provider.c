#include "image/pixels.h"
#include "provider_internal.h"
#include "reactor/syscalls.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;
static constexpr uint32_t none = GB_PROVIDER_NONE;
enum : uint32_t { GB_PROVIDER_DEFAULT_TURN_STEPS = 64, GB_PROVIDER_DEFAULT_TURN_BYTES = 65536 };
static thread_local uint32_t provider_turn_steps = GB_PROVIDER_DEFAULT_TURN_STEPS;
static thread_local uint32_t provider_turn_bytes = GB_PROVIDER_DEFAULT_TURN_BYTES;

void gb_provider_set_turn_budget_for_test(uint32_t steps, uint32_t bytes)
{
    provider_turn_steps = steps ? steps : GB_PROVIDER_DEFAULT_TURN_STEPS;
    provider_turn_bytes = bytes >= 2 ? bytes : GB_PROVIDER_DEFAULT_TURN_BYTES;
}

static void transaction_cancel(struct gb_provider *p, int error);
static void outbound_cancel(struct gb_provider *p);
static bool outbound_holds_input(const struct gb_provider *p);
void gb_provider_defer_effects(struct gb_provider *p, bool defer, bool awaiting_restore)
{
    if (p) {
        p->defer_effects = defer;
        p->staging_restore = defer && awaiting_restore;
    }
}

static int owned(const struct gb_provider *provider)
{
    return !provider                          ? -EINVAL
           : provider->owner != &owner_cookie ? -EXDEV
           : provider->in_publication         ? -EDEADLK
                                              : 0;
}
int gb_provider_publications(struct gb_provider *p, const struct gb_provider_publication_ops *ops,
                             void *owner)
{
    int r = owned(p);
    if (r)
        return r;
    if (!ops || !ops->begin || !ops->stage || !ops->commit || !ops->retire || !ops->finish)
        return -EINVAL;
    if (p->publication_ops || p->sequence || p->busy || p->initialized || p->stopping || p->closed)
        return -EBUSY;
    p->publication_ops = ops;
    p->publication_owner = owner;
    return 0;
}
int gb_provider_enable_pacing(struct gb_provider *p, struct gb_pacing *registry, size_t budget)
{
    int r = owned(p);
    if (r)
        return r;
    if (p->publication_ops || p->sequence || p->busy || p->initialized || p->stopping || p->closed)
        return -EBUSY;
    r = gb_model_pacing_create(&p->pacing, registry, p->epoch, budget);
    if (!r) {
        p->publication_ops = &gb_model_pacing_publications;
        p->publication_owner = p->pacing;
    }
    return r;
}
static void drop_init_effects(struct gb_provider *p)
{
    if (p->init_effects) {
        free(p->init_effects->status);
        free(p->init_effects);
        p->init_effects = nullptr;
    }
}
static uint32_t init_credit(const struct gb_provider *p)
{
    return p->init_effects ? p->init_effects->reserved : 0;
}
static uint32_t event_credit(const struct gb_provider *p)
{
    uint32_t free = p->limits.pending_events - p->queued - init_credit(p);
    return p->reserved >= free ? 0 : free - p->reserved;
}
static void credit_decreased(struct gb_provider *p)
{
    uint32_t available = event_credit(p);
    if (available < p->credit_seen)
        p->credit_seen = available;
}
static int resume_results(struct gb_provider *p)
{
    uint32_t available = event_credit(p);
    credit_decreased(p);
    if (!p->group) {
        p->credit_seen = available;
        p->resuming = false;
        return 0;
    }
    uint32_t budget = p->stopping ? provider_turn_steps : available - p->credit_seen;
    if (budget > provider_turn_steps)
        budget = provider_turn_steps;
    if (!budget) {
        p->resuming = false;
        return 0;
    }
    uint32_t count;
    bool pending;
    int r = gb_services_resume(p->group, budget, &count, &pending);
    if (r)
        return r;
    if (p->stopping)
        p->resuming = pending;
    else {
        p->credit_seen = pending ? p->credit_seen + count : available;
        p->resuming = p->credit_seen < available;
    }
    return 0;
}
static int compare_bytes(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    int result = n ? memcmp(a.data, b.data, n) : 0;
    return result ? result : (a.length > b.length) - (a.length < b.length);
}
static int grants_by_name(const void *a, const void *b)
{
    return compare_bytes(((const struct grant *)a)->name, ((const struct grant *)b)->name);
}
static int grants_by_handle(const void *a, const void *b)
{
    uint64_t x = ((const struct grant *)a)->service.capability,
             y = ((const struct grant *)b)->service.capability;
    return (x > y) - (x < y);
}
static struct grant *find_grant(struct gb_provider *p, uint64_t capability)
{
    uint32_t low = 0, high = p->grant_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (p->grants[middle].service.capability < capability)
            low = middle + 1;
        else
            high = middle;
    }
    return low < p->grant_count && p->grants[low].service.capability == capability ? &p->grants[low]
                                                                                   : nullptr;
}
static int authority(struct gb_provider *p, uint64_t handle, bool active,
                     struct gb_service_grant *info)
{
    gb_capability root;
    int r = gb_services_inspect(p->services, p->epoch, handle, info, &root);
    if (r)
        return find_grant(p, handle) ? r : -EPERM;
    struct grant *direct = find_grant(p, handle);
    struct grant *grant = direct ? direct : find_grant(p, root);
    if (!grant ||
        (direct && (info->kind != grant->service.kind || info->source != grant->service.source)) ||
        (!direct && (grant->service.kind != GB_CAP_ENDPOINT || info->kind < GB_CAP_STREAM_READ ||
                     info->kind > GB_CAP_STREAM_CLOSE)) ||
        info->result_limit > grant->service.result_limit)
        return -EPERM;
    if (p->group) {
        bool belongs;
        r = gb_services_owner_contains(p->group, handle, &belongs);
        if (r || !belongs)
            return r ? r : -EPERM;
    }
    return active && !info->active ? -ESHUTDOWN : 0;
}
static uint32_t find_table(const struct gb_provider *p, struct gb_bytes name)
{
    uint32_t low = 0, high = p->table_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const struct table *t = &p->tables[middle];
        if (compare_bytes((struct gb_bytes){t->name, t->name_length}, name) < 0)
            low = middle + 1;
        else
            high = middle;
    }
    if (low == p->table_count)
        return none;
    const struct table *t = &p->tables[low];
    return compare_bytes((struct gb_bytes){t->name, t->name_length}, name) ? none : low;
}
static int reserve(void **array, uint32_t *capacity, uint32_t count, size_t stride)
{
    if (count <= *capacity)
        return 0;
    size_t bytes;
    if (ckd_mul(&bytes, count, stride))
        return -EOVERFLOW;
    /* These arrays are private, unused workspace at growth. Copying their old
     * contents would add unbounded work without retaining useful information. */
    void *grown = malloc(bytes);
    if (!grown)
        return -ENOMEM;
    free(*array);
    *array = grown;
    *capacity = count;
    return 0;
}
static uint8_t *record_write(uint8_t *p, enum gb_record_kind kind, uint64_t operation,
                             uint32_t size)
{
    gb_put_u32(p, GB_RECORD_HEADER + size);
    p[4] = (uint8_t)kind;
    p[5] = (uint8_t)(kind >> 8);
    p[6] = p[7] = 0;
    gb_put_u64(p + 8, operation);
    return p + GB_RECORD_HEADER;
}
static uint32_t event_allocate(struct gb_provider *p)
{
    uint32_t index;
    if (p->event_free != none) {
        index = p->event_free;
        p->event_free = p->events[index].next;
    } else if (p->event_used < p->limits.pending_events)
        index = p->event_used++;
    else
        return none;
    p->events[index].next = none;
    p->events[index].service = p->events[index].action = false;
    if (p->tail != none)
        p->events[p->tail].next = index;
    else
        p->head = index;
    p->tail = index;
    ++p->queued;
    credit_decreased(p);
    return index;
}
#include "actions.h"
static int event_pop(struct gb_provider *p, bool acknowledge)
{
    uint32_t index = p->head;
    struct event *event = &p->events[index];
    int result = 0;
    if (event->service && acknowledge)
        result = gb_services_ack(p->services, p->epoch, event->result.capability,
                                 event->result.operation);
    if (event->action) {
        struct action_slot *action = &p->actions[event->action_index];
        if (action->phase != ACTION_QUEUED)
            abort();
        if (acknowledge)
            action_finish(p, event->action_index,
                          (struct gb_action_result){GB_ACTION_NOT_SENT, -ECANCELED, 0});
        else
            action->phase = ACTION_OFFERED;
    }
    p->head = event->next;
    if (p->head == none)
        p->tail = none;
    --p->queued;
    event->next = p->event_free;
    p->event_free = index;
    return result;
}
static int event_release(struct gb_provider *p)
{
    return event_pop(p, true);
}
static void encode_service(uint8_t *destination, const struct gb_service_result *result)
{
    if (result->kind != GB_CAP_TIMER) {
        uint8_t *p = record_write(destination, gb_capability_event(result->kind), result->operation,
                                  32 + result->bytes.length);
        gb_put_u64(p, result->capability);
        gb_put_u64(p + 8, result->source_id);
        gb_put_u64(p + 16, result->observed_ns);
        gb_put_u32(p + 24, (uint32_t)result->status);
        gb_put_u32(p + 28, result->bytes.length);
        if (result->bytes.length)
            memcpy(p + 32, result->bytes.data, result->bytes.length);
    } else {
        uint8_t *p = record_write(destination, GB_EVENT_TIMER, result->operation, 20);
        gb_put_u64(p, result->capability);
        gb_put_u64(p + 8, result->observed_ns);
        gb_put_u32(p + 16, (uint32_t)result->status);
    }
}
static void request_event(struct gb_provider *p, const struct gb_record_view *record, int status)
{
    uint32_t index = event_allocate(p);
    if (index == none)
        abort(); /* Phase-one credit reservation establishes this invariant. */
    struct event *event = &p->events[index];
    event->service = false;
    uint64_t capability = gb_get_u64(record->payload.data);
    if (record->kind == GB_COMMAND_CANCEL) {
        uint8_t *payload = record_write(event->encoded, GB_EVENT_CANCEL, record->operation, 20);
        gb_put_u64(payload, capability);
        gb_put_u64(payload + 8, gb_get_u64(record->payload.data + 8));
        gb_put_u32(payload + 16, (uint32_t)status);
        event->length = GB_RECORD_HEADER + 20;
        return;
    }
    struct grant *grant = find_grant(p, capability);
    struct gb_service_grant info = {0};
    if (grant)
        info = grant->service;
    else {
        int inspected = authority(p, capability, false, &info);
        if (inspected)
            info = (struct gb_service_grant){0};
    }
    struct gb_service_result result = {.capability = capability,
                                       .owner = p->epoch,
                                       .operation = record->operation,
                                       .status = status,
                                       .kind = gb_request_capability(record->kind),
                                       .source_id = info.source};
    const uint8_t zero[8] = {0};
    if (result.kind == GB_CAP_STREAM_WRITE)
        result.bytes = (struct gb_bytes){zero, 8};
    event->length =
        GB_RECORD_HEADER + (result.kind == GB_CAP_TIMER ? 20 : 32 + result.bytes.length);
    encode_service(event->encoded, &result);
}
static int revoke_provider(struct gb_provider *p)
{
    return p->group ? gb_services_owner_revoke(p->group)
                    : gb_services_revoke_owner(p->services, p->epoch);
}
static int fail_provider(struct gb_provider *p, int error)
{
    if (!p->fatal)
        p->fatal = error;
    p->stopping = true;
    drop_init_effects(p);
    if (gb_model_pacing_stop(p->pacing))
        abort();
    p->reserved = 0;
    outbound_cancel(p);
    if (p->control_sequence && p->control_sequence == p->sequence &&
        p->control_status == -EINPROGRESS) {
        if (!p->control_pending)
            p->control_pending = error;
        if (!outbound_holds_input(p)) {
            p->control_status = p->control_pending;
            p->control_pending = 0;
        }
    }
    transaction_cancel(p, error);
    int revoked = p->revoked ? 0 : revoke_provider(p);
    if (!revoked)
        p->revoked = true;
    int aborted = gb_worker_abort(p->worker, error);
    int preparation = gb_model_service_abort(p->preparer, error);
    return revoked < 0 ? revoked : aborted < 0 ? aborted : preparation;
}

static int attach_provider(struct gb_provider **out, struct gb_services *services,
                           struct gb_worker *worker, struct gb_model_service *preparer,
                           uint64_t epoch, const struct gb_provider_limits *limits,
                           const struct gb_provider_grant *grants, uint32_t count,
                           struct gb_bytes config, const struct gb_service_owner_lease *group)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (group) {
        if (group->services != services)
            return -EXDEV;
        uint64_t owner;
        bool active, drained;
        if (group->services != services)
            return -EXDEV;
        int r = gb_services_owner_identity(group, &owner);
        if (r < 0)
            return r;
        if (owner != epoch)
            return -EPERM;
        if ((r = gb_services_owner_state(group, &active, &drained)) < 0)
            return r;
        if (!active)
            return -ESHUTDOWN;
    }
    if (!services || !worker || !preparer || !epoch || !limits || !limits->call_timeout_ns ||
        !limits->pending_events || !limits->model_bytes || (count && !grants) ||
        (config.length && !config.data) ||
        limits->wasm.max_input_bytes < GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + 56 ||
        limits->wasm.max_output_bytes < GB_PROVIDER_HEADER + GB_RECORD_HEADER + 8 + 4)
        return -EINVAL;
    uint64_t actual_epoch;
    int identity_result = gb_worker_identity(worker, &actual_epoch);
    if (identity_result < 0 || actual_epoch != epoch)
        return identity_result < 0 ? identity_result : -EPERM;
    struct gb_model_service_status preparation;
    identity_result = gb_model_service_status(preparer, &preparation);
    if (identity_result < 0)
        return identity_result;
    if (preparation.epoch == epoch || preparation.busy || preparation.result_pending ||
        preparation.closing || preparation.closed)
        return -EPERM;
    if (preparation.artifact_bytes < limits->model_bytes ||
        preparation.max_input_bytes < limits->wasm.max_output_bytes - 44)
        return -EMSGSIZE;
    uint32_t initial = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER;
    if (!isfinite(limits->cpu_share) || limits->cpu_share < 0.0 ||
        (limits->cpu_share == 0.0 && limits->slice_target_ns))
        return -EINVAL;
    if (limits->cpu_share != 0.0 &&
        limits->wasm.max_output_bytes < 4 + GB_PROVIDER_HEADER + GB_COMPUTE_REPORT_RECORD)
        return -EMSGSIZE;
    size_t bytes = sizeof(struct gb_provider) +
                   (limits->cpu_share != 0.0 ? sizeof(struct gb_compute) : 0),
           array_bytes;
    if (ckd_mul(&array_bytes, count, sizeof(struct grant)) || ckd_add(&bytes, bytes, array_bytes) ||
        ckd_add(&bytes, bytes, config.length) || ckd_add(&initial, initial, config.length))
        return -EOVERFLOW;
    for (uint32_t i = 0; i < count; ++i) {
        if (!gb_model_identifier(grants[i].name))
            return -EINVAL;
        if (ckd_add(&bytes, bytes, grants[i].name.length) || ckd_add(&initial, initial, 48) ||
            ckd_add(&initial, initial, grants[i].name.length))
            return -EOVERFLOW;
    }
    if (initial > limits->wasm.max_input_bytes)
        return -EMSGSIZE;
    struct gb_provider *p = calloc(1, bytes);
    if (!p)
        return -ENOMEM;
    *p = (struct gb_provider){.owner = &owner_cookie,
                              .services = services,
                              .group = group,
                              .worker = worker,
                              .preparer = preparer,
                              .limits = *limits,
                              .epoch = epoch,
                              .grant_count = count,
                              .head = none,
                              .tail = none,
                              .event_free = none};
    p->checkpoint_limit = limits->wasm.max_output_bytes;
    p->grants = (void *)(p + 1);
    if (limits->cpu_share != 0.0) {
        p->compute = (void *)(p + 1);
        *p->compute = (struct gb_compute){
            .share = limits->cpu_share,
            .target_ns = limits->slice_target_ns ? limits->slice_target_ns : 1000000,
            .estimate = 32000};
        p->grants = (void *)(p->compute + 1);
    }
    uint8_t *text = (uint8_t *)(p->grants + count);
    int result = 0;
    for (uint32_t i = 0; i < count; ++i) {
        result = gb_services_describe(services, epoch, grants[i].capability, &p->grants[i].service);
        if (result < 0)
            goto fail;
        if (p->grants[i].service.result_limit > limits->wasm.max_input_bytes - GB_PROVIDER_HEADER -
                                                    GB_PROVIDER_LIMITS_RECORD - GB_RECORD_HEADER -
                                                    32) {
            result = -EMSGSIZE;
            goto fail;
        }
        memcpy(text, grants[i].name.data, grants[i].name.length);
        p->grants[i].name = (struct gb_bytes){text, grants[i].name.length};
        text += grants[i].name.length;
    }
    qsort(p->grants, count, sizeof(*p->grants), grants_by_name);
    for (uint32_t i = 1; i < count; ++i)
        if (!grants_by_name(&p->grants[i - 1], &p->grants[i])) {
            result = -EINVAL;
            goto fail;
        }
    qsort(p->grants, count, sizeof(*p->grants), grants_by_handle);
    for (uint32_t i = 1; i < count; ++i)
        if (!grants_by_handle(&p->grants[i - 1], &p->grants[i])) {
            result = -EINVAL;
            goto fail;
        }
    if (config.length)
        memcpy(text, config.data, config.length);
    p->config = (struct gb_bytes){text, config.length};
    if (!group) {
        result = gb_services_owner_borrow(services, epoch, &p->owned_group);
        if (result)
            goto fail;
        p->group = &p->owned_group;
    }
    if (ckd_mul(&array_bytes, limits->pending_events, sizeof(*p->events))) {
        result = -EOVERFLOW;
        goto fail;
    }
    p->events = malloc(array_bytes);
    if (!p->events) {
        result = -ENOMEM;
        goto fail;
    }
    *out = p;
    return 0;
fail:
    if (p->owned_group.services) {
        int released = gb_services_owner_release(&p->owned_group);
        if (released)
            abort();
    }
    free(p);
    return result;
}
int gb_provider_attach(struct gb_provider **out, struct gb_services *services,
                       struct gb_worker *worker, struct gb_model_service *preparer, uint64_t epoch,
                       const struct gb_provider_limits *limits,
                       const struct gb_provider_grant *grants, uint32_t count,
                       struct gb_bytes config)
{
    return attach_provider(out, services, worker, preparer, epoch, limits, grants, count, config,
                           nullptr);
}
int gb_provider_attach_group(struct gb_provider **out, struct gb_services *services,
                             struct gb_worker *worker, struct gb_model_service *preparer,
                             uint64_t epoch, const struct gb_provider_limits *limits,
                             const struct gb_provider_grant *grants, uint32_t count,
                             struct gb_bytes config, const struct gb_service_owner_lease *group)
{
    if (!group) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    return attach_provider(out, services, worker, preparer, epoch, limits, grants, count, config,
                           group);
}

static int accept_result(struct gb_provider *p, const struct gb_service_result *result, bool parked)
{
    int error = owned(p);
    if (error < 0 || !result)
        return error < 0 ? error : -EINVAL;
    if (result->owner != p->epoch)
        return -EPROTO;
    struct gb_service_grant info;
    error = authority(p, result->capability, false, &info);
    if (error || result->kind != info.kind || result->status > 0 ||
        result->bytes.length > info.result_limit || (result->bytes.length && !result->bytes.data))
        return error ? error : -EPROTO;
    if (!p->stopping && !p->closed && !event_credit(p))
        return -EAGAIN;
    error = parked ? gb_services_claim_parked(p->group, result)
                   : gb_services_validate_result(p->services, result);
    if (error)
        return error;
    if (p->stopping || p->closed)
        return gb_services_ack(p->services, p->epoch, result->capability, result->operation);
    uint32_t index = event_allocate(p);
    if (index == none)
        return -EAGAIN;
    p->events[index].service = true;
    p->events[index].result = *result;
    p->events[index].length =
        GB_RECORD_HEADER + (result->kind == GB_CAP_TIMER ? 20 : 32 + result->bytes.length);
    return 0;
}

int gb_provider_deliver(struct gb_provider *p, const struct gb_service_result *result)
{
    return accept_result(p, result, false);
}
/* An active compute provider may use every event credit again on its next
 * invocation. Transfer parked service loans directly into the next input
 * prefix before reserving that credit. An action slot can wait independently
 * of the current worker reply. Alternate the two FIFOs under contention. */
static int resume_inbox(struct gb_provider *p)
{
    if (!p->compute && !p->action_wait_tail)
        return resume_results(p);
    if (p->busy || p->quiesced) {
        /* The direct handoff needs a free invocation boundary. The outbound
         * reservation records the credit reduction, so its later release
         * schedules another pass without polling a busy worker. */
        p->resuming = false;
        return 0;
    }
    uint32_t available = event_credit(p);
    if (!p->action_wait_tail && !p->resuming && available <= p->credit_seen)
        return 0;
    p->resuming = false;
    uint32_t used = 0;
    while (used < provider_turn_steps && event_credit(p)) {
        if (!p->action_wait_tail || !p->action_turn) {
            struct gb_service_result next;
            int got = p->group ? gb_services_parked_head(p->group, &next) : 0;
            if (got < 0)
                return got;
            if (got) {
                int r = accept_result(p, &next, true);
                if (r)
                    return r; /* Failed authority or framing leaves the original loan parked. */
                p->action_turn = true;
                ++used;
                continue;
            }
        }
        if (!p->action_wait_tail)
            break;
        action_event(p, action_unwait(p));
        p->action_turn = false;
        ++used;
    }
    p->credit_seen = event_credit(p);
    p->resuming = used == provider_turn_steps && p->credit_seen;
    return 0;
}
#include "outbound.h"
#include "transaction.h"
int gb_provider_progress(struct gb_provider *p)
{
    int result = owned(p);
    if (result < 0)
        return result;
    result = gb_model_service_progress(p->preparer);
    if (result < 0)
        return result;
    struct gb_model_service_status preparation;
    result = gb_model_service_status(p->preparer, &preparation);
    if (result < 0)
        return result;
    p->preparer_closed = preparation.closed;
    if ((preparation.fatal || preparation.closed) && !p->stopping) {
        result = fail_provider(p, preparation.fatal ? preparation.fatal : -ECHILD);
        if (result < 0)
            return result;
    }
    result = gb_worker_progress(p->worker);
    if (result < 0)
        return result;
    struct gb_worker_notice notice;
    while ((result = gb_worker_next(p->worker, &notice)) > 0) {
        if (!p->fatal && notice.status &&
            (notice.kind == GB_WORKER_NOTICE_READY || notice.kind == GB_WORKER_NOTICE_RESULT))
            p->diagnostic = notice.diagnostic;
        if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            p->worker_closed = true;
            outbound_source_done(p);
            if (!p->stopping || notice.status) {
                result = fail_provider(p, notice.status ? notice.status : -ECHILD);
                if (result < 0)
                    return result;
            }
            if (p->transaction.phase == TX_NONE && p->outbound.run.phase == OUT_NONE)
                p->busy = false;
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            result = fail_provider(p, notice.status);
            if (result < 0)
                return result;
        } else if (notice.kind == GB_WORKER_NOTICE_READY) {
            if (notice.status || notice.length) {
                result = fail_provider(p, notice.status ? notice.status : -EPROTO);
                if (result < 0)
                    return result;
            } else
                p->ready = true;
        } else if (p->stopping && p->call != GB_PROVIDER_SHUTDOWN) {
            outbound_source_done(p);
            /* Revocation precedes publication of any unvalidated transaction.
             * A completed worker frame remains owned until all preparation
             * leases finish, even though this generation can no longer publish. */
            if (p->transaction.phase == TX_NONE && p->outbound.run.phase == OUT_NONE)
                p->busy = false;
        } else {
            outbound_source_done(p);
            result = 0;
            if (p->compute && !p->stopping && !notice.status) {
                uint64_t cpu;
                result = gb_worker_cpu_time(p->worker, &cpu);
                if (!result && cpu < p->compute->start_cpu)
                    result = -EPROTO;
                if (!result)
                    gb_compute_charge(p->compute, cpu);
            }
            if (!result)
                result = process_reply(p, &notice);
            if (result < 0) {
                int failed = fail_provider(p, result);
                if (failed < 0)
                    return failed;
                if (p->transaction.phase == TX_NONE && p->outbound.run.phase == OUT_NONE)
                    p->busy = false;
            }
        }
    }
    if (result < 0)
        return result;
    if (p->outbound.run.phase != OUT_NONE) {
        if (p->outbound.run.phase < OUT_DETACH) {
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (result < 0 || now >= p->deadline) {
                result = fail_provider(p, result < 0 ? result : -ETIMEDOUT);
                if (result < 0)
                    return result;
            }
        }
        result = outbound_progress(p);
        if (result < 0) {
            result = fail_provider(p, result);
            if (result < 0)
                return result;
        }
    }
    if (p->outbound.run.phase == OUT_NONE && p->transaction.phase != TX_NONE &&
        !(p->transaction.parked && p->defer_effects && !p->stopping)) {
        if (!p->transaction.error && p->transaction.phase != TX_CLEANUP) {
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (!result && p->transaction.parked) {
                uint64_t remaining = p->transaction.deadline;
                p->transaction.deadline =
                    remaining < UINT64_MAX - now ? now + remaining : UINT64_MAX - 1;
                p->transaction.parked = false;
            }
            if (result < 0 || now >= p->transaction.deadline) {
                result = fail_provider(p, result < 0 ? result : -ETIMEDOUT);
                if (result < 0)
                    return result;
            }
        }
        result = transaction_progress(p);
        if (result) {
            p->busy = false;
            if (result < 0 && !(p->stopping && result == -ECANCELED)) {
                result = fail_provider(p, result);
                if (result < 0)
                    return result;
            } else if (!p->stopping && p->call == GB_PROVIDER_INIT)
                p->initialized = true;
            else if (p->call == GB_PROVIDER_SHUTDOWN)
                p->shutdown_sent = true;
        }
    }
    if (p->stopping) {
        result = gb_model_pacing_progress(p->pacing, provider_turn_steps);
        if (result < 0)
            return result;
        for (uint32_t i = 0;
             i < provider_turn_steps && p->head != none && p->outbound.run.phase != OUT_DETACH;
             ++i) {
            result = event_release(p);
            if (result < 0)
                return result;
        }
        result = p->revoked ? 0 : revoke_provider(p);
        if (result < 0)
            return result;
        p->revoked = true;
        if (!preparation.closing) {
            uint64_t now, end;
            result = gb_sys_monotonic(&now);
            if (result < 0 || ckd_add(&end, now, p->limits.call_timeout_ns))
                return result < 0 ? result : -EOVERFLOW;
            result = gb_model_service_stop(p->preparer, end);
            if (result < 0)
                return result;
        }
        result = resume_results(p);
        if (result)
            return result;
        if (p->outbound.run.phase == OUT_NONE && !p->queued)
            actions_stop(p);
        p->closed = p->worker_closed && p->preparer_closed && p->transaction.phase == TX_NONE &&
                    p->outbound.run.phase == OUT_NONE && !p->queued && !p->resuming &&
                    p->action_stop_cursor == p->action_used && gb_model_pacing_stopped(p->pacing);
        if (!p->worker_closed && !p->fatal && p->ready && !p->busy) {
            if (p->initialized && !p->shutdown_sent)
                return invoke(p, GB_PROVIDER_SHUTDOWN, (struct gb_bytes){});
            if (!p->worker_stop_sent) {
                uint64_t now, end;
                result = gb_sys_monotonic(&now);
                if (result < 0 || ckd_add(&end, now, p->limits.call_timeout_ns))
                    return result < 0 ? result : -EOVERFLOW;
                result = gb_worker_shutdown(p->worker, end);
                if (!result)
                    p->worker_stop_sent = true;
                return result;
            }
        }
        return 0;
    }
    result = resume_inbox(p);
    if (result)
        return result;
    if (p->ready && preparation.ready && !p->busy && !p->quiesced) {
        if (!p->initialized)
            return invoke(p, GB_PROVIDER_INIT, (struct gb_bytes){});
        if (p->defer_effects)
            return 0;
        if (p->quiescing && !p->quiesce_sent) {
            result = invoke(p, GB_PROVIDER_QUIESCE, (struct gb_bytes){});
            if (!result)
                p->quiesce_sent = true;
            return result;
        }
        bool events = p->head != none || p->more || p->continuation;
        if (p->compute && !p->paused && (events || p->compute->ceiling)) {
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (result)
                return result;
            if (now < gb_compute_due(p->compute, events))
                return 0;
            bool separate_action = p->head != none && p->events[p->head].action &&
                                   p->limits.wasm.max_output_bytes <
                                       8 + GB_PROVIDER_HEADER + 2 * GB_RECORD_HEADER +
                                           GB_ACTION_RESULT_BYTES + GB_COMPUTE_REPORT_RECORD;
            if (!p->continuation && !separate_action && p->compute->ceiling &&
                p->compute->wake <= now)
                return invoke(p, GB_PROVIDER_STEP, (struct gb_bytes){});
        }
        if (events && !p->paused)
            return invoke(p, GB_PROVIDER_EVENTS, (struct gb_bytes){});
    }
    return 0;
}
int gb_provider_quiesce(struct gb_provider *p)
{
    int r = owned(p);
    if (r)
        return r;
    if (p->stopping || p->closed)
        return -ESHUTDOWN;
    if (!p->initialized)
        return -EAGAIN;
    p->quiescing = true;
    p->paused = false;
    return 0;
}
int gb_provider_abort(struct gb_provider *p, int error)
{
    int r = owned(p);
    return r || error >= 0 ? (r ? r : -EINVAL) : fail_provider(p, error);
}
int gb_provider_stop(struct gb_provider *p)
{
    int result = owned(p);
    if (result < 0)
        return result;
    p->stopping = true;
    drop_init_effects(p);
    if (gb_model_pacing_stop(p->pacing))
        abort();
    p->reserved = 0;
    outbound_cancel(p);
    if (p->call != GB_PROVIDER_SHUTDOWN)
        transaction_cancel(p, -ECANCELED);
    if (p->control_status == -EINPROGRESS) {
        if (!p->control_pending)
            p->control_pending = -ECANCELED;
        if (!outbound_holds_input(p)) {
            p->control_status = p->control_pending;
            p->control_pending = 0;
        }
    }
    return gb_provider_progress(p);
}
int gb_provider_pause(struct gb_provider *p, bool paused)
{
    int result = owned(p);
    if (result < 0)
        return result;
    if (p->stopping || p->closed)
        return -ESHUTDOWN;
    p->paused = paused;
    return 0;
}
static int control(struct gb_provider *p, enum gb_provider_call call, struct gb_bytes state,
                   uint64_t *sequence)
{
    int result = owned(p);
    if (result < 0 || !sequence)
        return result < 0 ? result : -EINVAL;
    if (p->stopping || p->closed)
        return -ESHUTDOWN;
    if (!p->initialized || p->busy || !p->paused)
        return -EBUSY;
    if (call == GB_PROVIDER_RESTORE && p->events_started)
        return -EPERM;
    result = invoke(p, call, state);
    if (!result) {
        p->control_sequence = p->sequence;
        p->control_status = -EINPROGRESS;
        p->control_pending = 0;
        *sequence = p->sequence;
    }
    return result;
}
int gb_provider_save(struct gb_provider *p, uint64_t *sequence)
{
    return control(p, GB_PROVIDER_SAVE, (struct gb_bytes){}, sequence);
}
int gb_provider_restore_borrowed(struct gb_provider *p, struct gb_bytes state, uint64_t *sequence)
{
    return control(p, GB_PROVIDER_RESTORE, state, sequence);
}
int gb_provider_control_status(struct gb_provider *p, uint64_t sequence)
{
    int result = owned(p);
    if (result < 0)
        return result;
    return sequence && p->control_sequence == sequence ? p->control_status : -ESTALE;
}
void gb_checkpoint_acquire(struct gb_checkpoint *state)
{
    if (state && state->references++ == SIZE_MAX)
        abort();
}
void gb_checkpoint_release(struct gb_checkpoint *state)
{
    if (state && !--state->references)
        free(state);
}
struct gb_bytes gb_checkpoint_bytes(const struct gb_checkpoint *state)
{
    return state ? (struct gb_bytes){state->data, state->length} : (struct gb_bytes){};
}
static int checkpoint_status(struct gb_provider *p, uint64_t sequence)
{
    int result = owned(p);
    if (result < 0)
        return result;
    if (!sequence || p->checkpoint_sequence != sequence) {
        result = gb_provider_control_status(p, sequence);
        return result ? result : -ESTALE;
    }
    return 0;
}
int gb_provider_checkpoint(struct gb_provider *p, uint64_t sequence, struct gb_bytes *state)
{
    if (!state)
        return -EINVAL;
    int r = checkpoint_status(p, sequence);
    if (!r)
        *state = gb_checkpoint_bytes(p->checkpoint);
    return r;
}
int gb_provider_retain_checkpoint(struct gb_provider *p, uint64_t sequence,
                                  struct gb_checkpoint **out)
{
    if (!out)
        return -EINVAL;
    int r = checkpoint_status(p, sequence);
    if (!r) {
        gb_checkpoint_acquire(p->checkpoint);
        *out = p->checkpoint;
    }
    return r;
}
int gb_provider_diagnostic(const struct gb_provider *p, struct gb_wasm_error *error)
{
    int r = owned(p);
    if (r < 0 || !error)
        return r < 0 ? r : -EINVAL;
    if (!p->diagnostic.error)
        return -ENODATA;
    *error = p->diagnostic;
    return 0;
}
int gb_provider_status(const struct gb_provider *p, struct gb_provider_status *status)
{
    int result = owned(p);
    if (result < 0 || !status)
        return result < 0 ? result : -EINVAL;
    const struct transaction *t = &p->transaction;
    bool local = t->phase != TX_NONE && t->phase != TX_WAIT &&
                 !(t->phase == TX_CLEANUP && t->preparation_sequence);
    if (t->parked && p->defer_effects && !p->stopping)
        local = false;
    enum outbound_phase sending = p->outbound.run.phase;
    if (sending != OUT_NONE)
        local = sending != OUT_WAIT;
    if (p->stopping && sending == OUT_NONE && !p->queued && p->action_stop_cursor < p->action_used)
        local = true;
    bool events = p->more || p->continuation || (p->initialized && p->head != none);
    bool demand = !p->stopping && !p->paused && !p->defer_effects && !p->busy && !p->quiesced &&
                  (events || (p->compute && p->compute->ceiling));
    if (p->quiescing && !p->stopping && !p->quiesce_sent && !p->busy)
        local = true;
    uint64_t due = demand && p->compute ? gb_compute_due(p->compute, events) : 0;
    *status = (struct gb_provider_status){
        .epoch = p->epoch,
        .revision = p->revision,
        .published_ns = p->published,
        .completed_actions = p->action_completed,
        .model_bytes = p->model_bytes + p->model_stream.total +
                       (p->transaction.committed ? 0 : p->transaction.candidate_bytes),
        .queued_events = p->queued,
        .tables = p->table_count,
        .fatal_offset = p->fatal ? p->fatal_offset : 0,
        .reported_error = p->reported,
        .fatal_error = p->fatal,
        .initialized = p->initialized,
        .busy = p->busy,
        .closed = p->closed,
        .compute_wake_ns = due,
        .quiesced = p->quiesced && !p->busy,
        .quiesce_error = p->quiesce_error,
        .runnable = local || p->resuming ||
                    (!p->busy && !p->quiesced && p->action_wait_tail && event_credit(p)) ||
                    (p->stopping && p->queued) ||
                    (p->stopping && !gb_model_pacing_stopped(p->pacing)) || (demand && !due)};
    return 0;
}
int gb_provider_compute_usage(const struct gb_provider *p, struct gb_compute_usage *out)
{
    int r = owned(p);
    if (r || !out)
        return r ? r : -EINVAL;
    const struct gb_compute *s = p->compute;
    if (!s)
        return -ENODATA;
    *out = (struct gb_compute_usage){s->calls,    s->steps,    s->cpu_ns,
                                     s->attempts, s->estimate, s->ceiling};
    return 0;
}
int gb_provider_model(struct gb_provider *p, struct gb_bytes name, struct gb_model **model)
{
    int result = owned(p);
    if (result < 0 || !model)
        return result < 0 ? result : -EINVAL;
    uint32_t index = find_table(p, name);
    if (index == none)
        return -ENOENT;
    *model = p->tables[index].model;
    gb_model_acquire(*model);
    return 0;
}
int gb_provider_capture_model(struct gb_provider *p, struct gb_bytes name,
                              struct gb_pacing_output *output,
                              struct gb_model_subscription *subscription, struct gb_model **model,
                              struct gb_pacing_capture *capture)
{
    int r = owned(p);
    if (r || !model || !capture)
        return r ? r : -EINVAL;
    if (!p->pacing)
        return -ENOTSUP;
    uint32_t index = find_table(p, name);
    if (index == none)
        return -ENOENT;
    const struct table *table = &p->tables[index];
    r = gb_model_pacing_capture(p->pacing, table->identity, output, subscription, capture);
    if (!r) {
        *model = table->model;
        gb_model_acquire(*model);
    }
    return r;
}
int gb_provider_destroy(struct gb_provider **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_provider *p = *handle;
    if (!p)
        return 0;
    int result = owned(p);
    if (result < 0)
        return result;
    if (!p->closed || p->queued || p->transaction.phase != TX_NONE || p->reserved ||
        p->outbound.run.phase != OUT_NONE || p->action_retained)
        return -EBUSY;
    result = gb_model_pacing_destroy(&p->pacing);
    if (result)
        return result;
    result = gb_worker_input_destroy(&p->outbound.input);
    if (result < 0)
        return result;
    if (p->owned_group.services) {
        result = gb_services_owner_release(&p->owned_group);
        if (result)
            return result;
    }
    if (p->outbound.metadata)
        free(p->outbound.metadata - GB_WORKER_HEADER_BYTES);
    free(p->outbound.acks);
    for (uint32_t i = 0; i < p->table_count; ++i) {
        free(p->tables[i].name);
        gb_model_release(p->tables[i].model);
    }
    if (p->model_stream.total)
        close(p->model_stream.fd);
    gb_checkpoint_release(p->checkpoint);
    gb_checkpoint_release(p->checkpoint_candidate);
    free(p->tables);
    free(p->next_tables);
    free(p->events);
    free(p->actions);
    free(p->records);
    free(p->sort);
    free(p->command_status);
    free(p->updates);
    free(p);
    *handle = nullptr;
    return 0;
}
int gb_provider_table(struct gb_provider *p, uint32_t index, struct gb_bytes *name,
                      struct gb_model **model)
{
    int result = owned(p);
    if (result < 0 || !name || !model)
        return result < 0 ? result : -EINVAL;
    if (index >= p->table_count)
        return -ENOENT;
    const struct table *table = &p->tables[index];
    *name = (struct gb_bytes){table->name, table->name_length};
    *model = table->model;
    gb_model_acquire(*model);
    return 0;
}

const void *gb_provider__owner_cookie(void)
{
    return &owner_cookie;
}
uint8_t *gb_provider__record_write(uint8_t *p, enum gb_record_kind kind, uint64_t operation,
                                   uint32_t size)
{
    return record_write(p, kind, operation, size);
}
int gb_provider__event_release(struct gb_provider *p)
{
    return event_release(p);
}
int gb_provider__resume_inbox(struct gb_provider *p)
{
    return resume_inbox(p);
}
uint64_t gb_provider__action_operation(const struct gb_provider *p, uint32_t index)
{
    return action_operation(p, index);
}
void gb_provider__actions_stop(struct gb_provider *p)
{
    actions_stop(p);
}
bool gb_provider__outbound_holds_input(const struct gb_provider *p)
{
    return outbound_holds_input(p);
}
void gb_provider__outbound_source_done(struct gb_provider *p)
{
    outbound_source_done(p);
}
int gb_provider__outbound_progress(struct gb_provider *p)
{
    return outbound_progress(p);
}
int gb_provider__invoke(struct gb_provider *p, enum gb_provider_call call, struct gb_bytes state)
{
    return invoke(p, call, state);
}
void gb_provider__merge_begin(struct transaction *t)
{
    merge_begin(t);
}
bool gb_provider__merge_step(struct gb_provider *p, uint32_t *credit)
{
    return merge_step(p, credit);
}
int gb_provider__match_step(struct gb_provider *p, uint32_t *credit)
{
    return match_step(p, credit);
}
uint32_t *gb_provider__ordered_updates(struct gb_provider *p)
{
    return ordered_updates(p);
}
uint32_t *gb_provider__ordered_lcps(struct gb_provider *p)
{
    return ordered_lcps(p);
}
void gb_provider__transaction_cancel(struct gb_provider *p, int error)
{
    transaction_cancel(p, error);
}
int gb_provider__process_reply(struct gb_provider *p, const struct gb_worker_notice *notice)
{
    return process_reply(p, notice);
}
int gb_provider__transaction_progress(struct gb_provider *p)
{
    return transaction_progress(p);
}
