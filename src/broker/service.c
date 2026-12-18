#include "reactor/syscalls.h"
#include "service_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static thread_local uint32_t service_turn_steps = GB_SERVICE_DEFAULT_TURN_STEPS;
static constexpr uint32_t none = GB_SERVICE_NONE;
static thread_local unsigned char owner_cookie;

void gb_services_set_turn_steps_for_test(uint32_t steps)
{
    service_turn_steps = steps ? steps : GB_SERVICE_DEFAULT_TURN_STEPS;
}

static int owned(const struct gb_services *services)
{
    if (!services)
        return -EINVAL;
    return services->owner == &owner_cookie ? 0 : -EXDEV;
}
static struct capability *at(const struct gb_services *services, uint32_t index)
{
    return gb_services__at(services, index);
}
#include "service_owners.h"
static bool network_revoked(const struct capability *cap);
static void network_release(struct capability *cap);
static int network_revoke(struct capability *cap);
static int network_cancel(struct capability *cap);
static void network_describe(const struct capability *cap, struct gb_service_grant *out,
                             gb_capability *root);
static int network_ack(struct capability *cap);
static int clock_cancel(struct capability *cap);
static int clock_step(struct gb_services *services);
static int frame_cancel(struct capability *cap);
static int image_cancel(struct capability *cap);
static int image_revoke(struct capability *cap);
static void image_release(struct capability *cap);
static void image_describe(const struct capability *cap, struct gb_service_grant *out);
static void image_result(const struct capability *cap, struct gb_service_result *out);
static bool block_complete(struct capability *cap, int result);
static int frame_revoke(struct capability *cap);
static void frame_release(struct capability *cap);
static void frame_describe(const struct capability *cap, struct gb_service_grant *out);
static void frame_result(const struct capability *cap, struct gb_service_result *out);
static int frame_clock_ready(struct capability *cap, struct gb_clock_wait *wait,
                             const struct gb_clock_observation *observation, int status);
static bool revoked(const struct capability *cap)
{
    return (cap->flags & REVOKED) || cap->domain->phase != DOMAIN_ACTIVE ||
           (gb_capability_network(cap->kind) && network_revoked(cap));
}
static int lookup(struct gb_services *services, uint64_t owner, gb_capability handle,
                  struct capability **out)
{
    int result = owned(services);
    if (result < 0)
        return result;
    uint32_t index = (uint32_t)handle;
    if (!handle || index >= services->used)
        return -ESTALE;
    struct capability *cap = at(services, index);
    if (cap->handle != handle || cap->phase == FREE || cap->phase == RETIRED)
        return -ESTALE;
    if (cap->domain->id != owner)
        return -EPERM;
    *out = cap;
    return 0;
}

static void unpend(struct capability *cap)
{
    if (cap->flags & CANCEL_PENDING) {
        struct gb_services *s = cap->services;
        if (cap->previous != none)
            at(s, cap->previous)->next = cap->next;
        else
            s->cancel_head = cap->next;
        if (cap->next != none)
            at(s, cap->next)->previous = cap->previous;
        else
            s->cancel_tail = cap->previous;
        cap->next = cap->previous = none;
        cap->flags &= (uint16_t)~CANCEL_PENDING;
        if (!--s->pending_cancels) {
            s->retry_at = s->retry_delay = 0;
            s->retry_error = 0;
        }
    }
}
static void pend(struct capability *cap)
{
    if (cap->flags & CANCEL_PENDING)
        return;
    struct gb_services *s = cap->services;
    cap->previous = s->cancel_tail;
    cap->next = none;
    if (s->cancel_tail != none)
        at(s, s->cancel_tail)->next = (uint32_t)cap->handle;
    else
        s->cancel_head = (uint32_t)cap->handle;
    s->cancel_tail = (uint32_t)cap->handle;
    cap->flags |= CANCEL_PENDING;
    ++s->pending_cancels;
}
static void publish(struct capability *cap)
{
    if (cap->target || cap->control) {
        cap->phase = WAIT_CONTROL;
        return;
    }
    unpend(cap);
    cap->phase = READY;
    cap->next = none;
    struct gb_services *services = cap->services;
    if (services->ready_tail != none)
        at(services, services->ready_tail)->next = (uint32_t)cap->handle;
    else
        services->ready_head = (uint32_t)cap->handle;
    services->ready_tail = (uint32_t)cap->handle;
    ++services->ready;
}
static void unlink_parked(struct capability *cap)
{
    struct gb_services *s = cap->services;
    struct domain *d = cap->domain;
    uint32_t index = (uint32_t)cap->handle;
    if (cap->next == index)
        d->blocked_tail = none;
    else {
        at(s, cap->previous)->next = cap->next;
        at(s, cap->next)->previous = cap->previous;
        if (d->blocked_tail == index)
            d->blocked_tail = cap->previous;
    }
    cap->next = cap->previous = none;
    --s->deferred;
}
static void unpark(struct capability *cap)
{
    unlink_parked(cap);
    publish(cap);
}
static int read_next(struct capability *cap)
{
    struct snapshot_buffer *buffer = &cap->file.buffer;
    uint8_t *destination;
    uint32_t length;
    if (buffer->length == buffer->limit) {
        destination = cap->eof_probe;
        length = 1;
    } else {
        uint32_t remaining = buffer->limit - buffer->length;
        length = remaining < IO_CHUNK ? remaining : IO_CHUNK;
        /* Admission reserved the declared snapshot extent. Kernel I/O fills
         * bounded chunks without a later realloc copying an accumulated read
         * through the reactor thread. Untouched malloc pages are not prefaulted. */
        destination = buffer->data + buffer->length;
    }
    return gb_reactor_io(cap->services->reactor, cap->domain->id, cap->file.source,
                         GB_IO_READ_ASYNC, destination, length, buffer->length, 0, cap,
                         &cap->target);
}
static int cancel_target(struct capability *cap)
{
    if (!cap->target || cap->control) {
        unpend(cap);
        return 0;
    }
    struct gb_services *s = cap->services;
    if (s->retry_at) {
        pend(cap);
        return 0;
    }
    int result = gb_reactor_cancel(s->reactor, cap->domain->id, cap->target, cap, &cap->control);
    if (!result) {
        unpend(cap);
        return 0;
    }
    pend(cap);
    s->retry_error = result;
    uint64_t now;
    int clock = gb_sys_monotonic(&now);
    if (clock < 0)
        return clock;
    if (!s->retry_delay)
        s->retry_delay = 1'000'000;
    if (ckd_add(&s->retry_at, now, s->retry_delay))
        s->retry_at = UINT64_MAX - 1;
    return result == -ENOMEM || result == -EOVERFLOW || result == -EAGAIN || result == -ENOSPC
               ? 0
               : result;
}

static int accept_service(void *context, const struct gb_io_event *event)
{
    struct capability *cap = context;
    struct gb_services *services = cap->services;
    int result = owned(services);
    if (result < 0)
        return result;
    if (cap->phase == FREE || cap->phase == RETIRED)
        return -ESTALE;
    if (event->context != cap || event->owner != cap->domain->id || event->flags)
        return -EPROTO;
    bool control = cap->control && event->ticket == cap->control;
    if (!control && (!cap->target || event->ticket != cap->target))
        return -ESTALE;
    /* Sources stay owned until the grant is freed, so retire cannot perform a
     * descriptor close here or ambiguously consume a ticket on a close error. */
    result = gb_reactor_retire(services->reactor, cap->domain->id, event->ticket);
    if (result < 0)
        return result;
    if (control) {
        cap->control = 0;
        if (cap->target && event->result < 0 && event->result != -ENOENT &&
            event->result != -EALREADY)
            return cancel_target(cap);
        if (!cap->target)
            publish(cap);
        return 0;
    }
    cap->target = 0;
    if ((cap->flags & CANCELLED) || revoked(cap))
        cap->status = -ECANCELED;
    else if (event->result < 0)
        cap->status = event->result;
    else if (gb_capability_storage(cap->kind) && !block_complete(cap, event->result))
        return 0;
    else if (cap->kind == GB_CAP_SNAPSHOT && event->result > 0) {
        struct snapshot_buffer *buffer = &cap->file.buffer;
        if (buffer->length == buffer->limit)
            cap->status = -EMSGSIZE;
        else {
            uint32_t remaining = buffer->limit - buffer->length;
            uint32_t requested = remaining < IO_CHUNK ? remaining : IO_CHUNK;
            if ((uint32_t)event->result > requested)
                return -EPROTO;
            buffer->length += (uint32_t)event->result;
            result = read_next(cap);
            if (!result)
                return 0;
            cap->status = result;
        }
    }
    if (!cap->status) {
        result = gb_sys_monotonic(&cap->observed);
        if (result < 0)
            cap->status = result;
        else if (cap->kind == GB_CAP_TIMER &&
                 ckd_add(&cap->timer.next_allowed, cap->observed, cap->timer.minimum_period))
            cap->timer.next_allowed = UINT64_MAX;
    }
    publish(cap);
    return 0;
}

static int allocate(struct gb_services *services, uint64_t owner, enum gb_capability_kind kind,
                    struct capability **out)
{
    if (!owner)
        return -EINVAL;
    struct domain *domain;
    int result = domain_get(services, owner, &domain);
    if (result < 0)
        return result;
    uint32_t index;
    uint64_t generation;
    if (services->free_head != none) {
        index = services->free_head;
        struct capability *cap = at(services, index);
        services->free_head = cap->next;
        generation = cap->handle >> 32;
    } else {
        if (services->used == UINT32_MAX) {
            result = -EOVERFLOW;
            goto failed;
        }
        index = services->used;
        if ((index >> CHUNK_SHIFT) == services->chunks_count) {
            if (services->chunks_count == services->chunks_capacity) {
                uint32_t capacity = services->chunks_capacity ? services->chunks_capacity * 2 : 4;
                size_t bytes;
                if (capacity < services->chunks_capacity ||
                    ckd_mul(&bytes, capacity, sizeof(*services->chunks))) {
                    result = -EOVERFLOW;
                    goto failed;
                }
                void *grown = realloc(services->chunks, bytes);
                if (!grown) {
                    result = -ENOMEM;
                    goto failed;
                }
                services->chunks = grown;
                services->chunks_capacity = capacity;
            }
            struct capability *chunk = malloc(CHUNK_SIZE * sizeof(*chunk));
            if (!chunk) {
                result = -ENOMEM;
                goto failed;
            }
            services->chunks[services->chunks_count++] = chunk;
        }
        ++services->used;
        generation = 1;
    }
    struct capability *cap = at(services, index);
    *cap = (struct capability){.sink = {accept_service},
                               .services = services,
                               .domain = domain,
                               .handle = generation << 32 | index,
                               .phase = IDLE,
                               .kind = kind,
                               .next = none,
                               .previous = none,
                               .owner_next = domain->head,
                               .owner_previous = none};
    if (domain->head != none)
        at(services, domain->head)->owner_previous = index;
    domain->head = index;
    ++domain->live;
    ++services->live;
    *out = cap;
    return 0;
failed:
    domain_maybe_free(services, domain);
    return result;
}

static int release(struct capability *cap)
{
    struct gb_services *services = cap->services;
    struct domain *domain = cap->domain;
    int result = 0;
    unpend(cap);
    if (!(cap->flags & REVOKED))
        owner_unlist(cap);
    if (gb_capability_storage(cap->kind)) {
        if (cap->block.source) {
            int fd = -1;
            if (!cap->block.before && !cap->block.after &&
                !gb_reactor_source_borrow(services->reactor, domain->id, cap->block.source, &fd))
                (void)flock(fd, LOCK_UN);
            result = gb_reactor_source_release(services->reactor, domain->id, cap->block.source);
        }
        if (cap->block.before)
            at(services, cap->block.before - 1)->block.after = cap->block.after;
        if (cap->block.after) {
            struct capability *next = at(services, cap->block.after - 1);
            next->block.before = cap->block.before;
            if (!next->block.before) {
                const struct gb_service_drain_watch *watch =
                    next->block.storage->predecessor_drained;
                next->block.storage->offset = 0;
                if (!revoked(next))
                    watch->notify(watch->owner);
            }
        }
        if (cap->block.storage) {
            services->buffer_bytes -= gb_block_storage_bytes(cap->block.storage->chunk);
            free(cap->block.storage);
        }
    } else if (cap->kind == GB_CAP_SNAPSHOT) {
        if (cap->file.source)
            result = gb_reactor_source_release(services->reactor, domain->id, cap->file.source);
        services->buffer_bytes -= cap->file.buffer.limit;
        free(cap->file.buffer.data);
    } else if (cap->kind == GB_CAP_CLOCK) {
        if (cap->clock) {
            services->buffer_bytes -= sizeof(*cap->clock);
            free(cap->clock);
        }
    } else if (cap->kind == GB_CAP_FRAME)
        frame_release(cap);
    else if (cap->kind == GB_CAP_IMAGE)
        image_release(cap);
    else if (gb_capability_network(cap->kind))
        network_release(cap);
    --services->live;
    --domain->live;
    cap->domain = nullptr;
    uint32_t generation = (uint32_t)(cap->handle >> 32);
    if (generation == UINT32_MAX)
        cap->phase = RETIRED;
    else {
        cap->handle += UINT64_C(1) << 32;
        cap->phase = FREE;
        cap->next = services->free_head;
        services->free_head = (uint32_t)cap->handle;
    }
    domain_maybe_free(services, domain);
    return result;
}

int gb_services_create(struct gb_services **out, struct gb_reactor *reactor)
{
    if (!out || !reactor)
        return -EINVAL;
    *out = nullptr;
    struct gb_reactor_stats stats;
    int result = gb_reactor_get_stats(reactor, &stats);
    if (result < 0)
        return result;
    struct gb_services *services = calloc(1, sizeof(*services));
    if (!services)
        return -ENOMEM;
    *services = (struct gb_services){.owner = &owner_cookie,
                                     .reactor = reactor,
                                     .free_head = none,
                                     .ready_head = none,
                                     .ready_tail = none,
                                     .cancel_head = none,
                                     .cancel_tail = none};
    *out = services;
    return 0;
}
int gb_services_describe(struct gb_services *services, uint64_t owner, gb_capability capability,
                         struct gb_service_grant *grant)
{
    if (!grant)
        return -EINVAL;
    struct gb_service_grant current;
    int result = gb_services_inspect(services, owner, capability, &current, nullptr);
    if (result)
        return result;
    if (!current.active)
        return -ESHUTDOWN;
    *grant = current;
    return 0;
}
int gb_services_inspect(struct gb_services *services, uint64_t owner, gb_capability capability,
                        struct gb_service_grant *grant, gb_capability *root)
{
    if (!grant)
        return -EINVAL;
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result)
        return result;
    *grant = (struct gb_service_grant){
        .capability = capability, .kind = cap->kind, .active = !revoked(cap)};
    if (root)
        *root = capability;
    if (cap->kind == GB_CAP_SNAPSHOT) {
        grant->source = cap->file.identity;
        grant->limit = cap->file.buffer.limit;
        grant->result_limit = cap->file.buffer.limit;
    } else if (cap->kind == GB_CAP_TIMER)
        grant->limit = cap->timer.minimum_period;
    else if (gb_capability_storage(cap->kind)) {
        grant->source = cap->block.identity;
        struct gb_block_storage *b = cap->block.storage;
        grant->limit = cap->kind == GB_CAP_ASSET ? b->capacity : b->chunk;
        grant->result_limit =
            cap->kind == GB_CAP_ASSET ? b->chunk : gb_block_result_limit(b->chunk);
    } else if (cap->kind == GB_CAP_CLOCK) {
        grant->source = services->clock_epoch;
        grant->limit = cap->clock->formatting;
        grant->result_limit =
            cap->clock->formatting ? GB_CLOCK_FORMATTED_MAX_BYTES : GB_CLOCK_OBSERVATION_BYTES;
    } else if (cap->kind == GB_CAP_FRAME)
        frame_describe(cap, grant);
    else if (cap->kind == GB_CAP_IMAGE)
        image_describe(cap, grant);
    else
        network_describe(cap, grant, root);
    return 0;
}
int gb_services_grant_snapshot(struct gb_services *services, uint64_t owner, int fd,
                               uint32_t max_bytes, uint64_t source_id, gb_capability *capability)
{
    int result = owned(services);
    if (result < 0 || !capability || !max_bytes || !source_id)
        return result < 0 ? result : -EINVAL;
    *capability = 0;
    int flags = fcntl(fd, F_GETFL);
    struct stat info;
    if (flags < 0 || fstat(fd, &info) < 0)
        return -errno;
    if ((flags & O_ACCMODE) != O_RDONLY || !S_ISREG(info.st_mode))
        return -EPERM;
    return gb_services_grant_prepared_snapshot(services, owner, fd, max_bytes, source_id,
                                               capability);
}
int gb_services_grant_prepared_snapshot(struct gb_services *services, uint64_t owner, int fd,
                                        uint32_t max_bytes, uint64_t source_id,
                                        gb_capability *capability)
{
    int result = owned(services);
    if (result < 0 || !capability || !max_bytes || !source_id || fd < 0)
        return result < 0 ? result : -EINVAL;
    *capability = 0;
    struct capability *cap;
    result = allocate(services, owner, GB_CAP_SNAPSHOT, &cap);
    if (result < 0)
        return result;
    cap->file.buffer.data = malloc(max_bytes);
    if (!cap->file.buffer.data) {
        (void)release(cap);
        return -ENOMEM;
    }
    cap->file.buffer.limit = max_bytes;
    services->buffer_bytes += max_bytes;
    result = gb_reactor_source_adopt(services->reactor, owner, fd, &cap->file.source);
    if (result < 0) {
        (void)release(cap);
        return result;
    }
    cap->file.identity = source_id;
    *capability = cap->handle;
    return 0;
}
int gb_services_grant_timer(struct gb_services *services, uint64_t owner, uint64_t minimum_delay_ns,
                            gb_capability *capability)
{
    int result = owned(services);
    if (result < 0 || !capability)
        return result < 0 ? result : -EINVAL;
    *capability = 0;
    struct capability *cap;
    result = allocate(services, owner, GB_CAP_TIMER, &cap);
    if (result < 0)
        return result;
    cap->timer.minimum_period = minimum_delay_ns;
    *capability = cap->handle;
    return 0;
}
static int admit(struct capability *cap, enum gb_capability_kind kind, uint64_t operation)
{
    if (revoked(cap))
        return -ESHUTDOWN;
    if (cap->kind != kind)
        return -EPERM;
    if (!operation || operation <= cap->last_operation)
        return -ESTALE;
    cap->last_operation = operation;
    if (cap->phase != IDLE)
        return -EBUSY;
    return 0;
}
#include "service_blocks.h"
#include "service_clocks.h"
#include "service_frame_plans.h"
#include "service_images.h"
#include "service_streams.h"
int gb_services_snapshot(struct gb_services *services, uint64_t owner, gb_capability capability,
                         uint64_t operation)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0 || (result = admit(cap, GB_CAP_SNAPSHOT, operation)) < 0)
        return result;
    cap->file.buffer.length = 0;
    result = read_next(cap);
    if (result < 0)
        return result;
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->status = 0;
    cap->observed = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    ++services->operations;
    return 0;
}
int gb_services_timer(struct gb_services *services, uint64_t owner, gb_capability capability,
                      uint64_t operation, uint64_t when_ns)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0 || (result = admit(cap, GB_CAP_TIMER, operation)) < 0)
        return result;
    if (cap->timer.minimum_period && when_ns < cap->timer.next_allowed)
        return -ERANGE;
    result = gb_reactor_at(services->reactor, owner, when_ns, cap, &cap->target);
    if (result < 0)
        return result;
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->status = 0;
    cap->observed = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    ++services->operations;
    return 0;
}
int gb_services_cancel(struct gb_services *services, uint64_t owner, gb_capability capability,
                       uint64_t operation)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0)
        return result;
    if (cap->operation != operation)
        return -ESTALE;
    if (cap->phase != ACTIVE)
        return -ENOENT;
    if (gb_capability_network(cap->kind))
        return network_cancel(cap);
    if (cap->kind == GB_CAP_CLOCK)
        return clock_cancel(cap);
    if (cap->kind == GB_CAP_FRAME)
        return frame_cancel(cap);
    if (cap->kind == GB_CAP_IMAGE)
        return image_cancel(cap);
    cap->flags |= CANCELLED;
    if (cap->kind == GB_CAP_BLOCK && !cap->target) {
        cap->status = -ECANCELED;
        publish(cap);
        return 0;
    }
    return cancel_target(cap);
}
int gb_services_cancel_request(struct gb_services *s, uint64_t owner, gb_capability handle,
                               uint64_t request, uint64_t target)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r)
        return r;
    if (revoked(cap))
        return -ESHUTDOWN;
    if (!request || request <= cap->last_operation)
        return -ESTALE;
    cap->last_operation = request;
    return gb_services_cancel(s, owner, handle, target);
}
int gb_services_revoke(struct gb_services *services, uint64_t owner, gb_capability capability)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0)
        return result;
    if (!(cap->flags & REVOKED)) {
        owner_unlist(cap);
        cap->flags |= REVOKED;
    }
    if (cap->phase == DEFERRED)
        unpark(cap);
    if (gb_capability_network(cap->kind))
        return network_revoke(cap);
    if (cap->kind == GB_CAP_FRAME)
        return frame_revoke(cap);
    if (cap->kind == GB_CAP_IMAGE)
        return image_revoke(cap);
    if (cap->phase == IDLE)
        return release(cap);
    if (cap->phase == ACTIVE) {
        if (cap->kind == GB_CAP_CLOCK)
            return clock_cancel(cap);
        if (cap->kind == GB_CAP_FRAME)
            return frame_cancel(cap);
        if (cap->kind == GB_CAP_BLOCK)
            return gb_services_cancel(services, owner, capability, cap->operation);
        cap->flags |= CANCELLED;
        if (cap->flags & CANCEL_PENDING)
            return 0;
        return cancel_target(cap);
    }
    return 0;
}
static void revoke_domain(struct gb_services *services, struct domain *d)
{
    if (d->phase != DOMAIN_ACTIVE)
        return;
    (void)RB_REMOVE(owner_tree, &services->owners, d);
    d->drain_watch = nullptr;
    d->phase = d->head == none ? DOMAIN_DRAINING : DOMAIN_REVOKING;
    if (d->phase == DOMAIN_REVOKING)
        owner_enqueue(services, d);
}
int gb_services_owner_hold(struct gb_services *s, uint64_t owner,
                           struct gb_service_owner_lease *lease)
{
    int r = owned(s);
    if (r < 0 || !owner || !lease || lease->services || lease->group)
        return r < 0 ? r : -EINVAL;
    struct domain *d;
    if ((r = domain_get(s, owner, &d)) < 0)
        return r;
    if (d->held)
        return -EBUSY;
    d->held = true;
    *lease = (struct gb_service_owner_lease){.services = s, .group = d};
    return 0;
}
int gb_services_owner_borrow(struct gb_services *s, uint64_t owner,
                             struct gb_service_owner_lease *lease)
{
    int r = owned(s);
    if (r || !owner || !lease || lease->services || lease->group)
        return r ? r : -EINVAL;
    struct domain *d;
    r = domain_get(s, owner, &d);
    if (r)
        return r;
    if (d->observers == UINT64_MAX)
        return -EOVERFLOW;
    ++d->observers;
    *lease = (struct gb_service_owner_lease){.services = s, .group = d, .shared = true};
    return 0;
}
static int owner_lease(const struct gb_service_owner_lease *lease)
{
    if (!lease || !lease->services || !lease->group)
        return -EINVAL;
    int r = owned(lease->services);
    if (r < 0)
        return r;
    const struct domain *d = lease->group;
    return (lease->shared ? d->observers != 0 : d->held) ? 0 : -ESTALE;
}
int gb_services_owner_state(const struct gb_service_owner_lease *lease, bool *active, bool *drained)
{
    int r = owner_lease(lease);
    if (r < 0 || !active || !drained)
        return r < 0 ? r : -EINVAL;
    const struct domain *d = lease->group;
    *active = d->phase == DOMAIN_ACTIVE;
    *drained = d->phase == DOMAIN_DRAINING && !d->live;
    return 0;
}
int gb_services_owner_identity(const struct gb_service_owner_lease *lease, uint64_t *out)
{
    int r = owner_lease(lease);
    if (r < 0 || !out)
        return r < 0 ? r : -EINVAL;
    *out = ((const struct domain *)lease->group)->id;
    return 0;
}
int gb_services_owner_revoke(const struct gb_service_owner_lease *lease)
{
    int r = owner_lease(lease);
    if (r < 0)
        return r;
    revoke_domain(lease->services, lease->group);
    return 0;
}
int gb_services_owner_contains(const struct gb_service_owner_lease *lease, uint64_t handle,
                               bool *contains)
{
    int r = owner_lease(lease);
    if (r < 0 || !contains)
        return r < 0 ? r : -EINVAL;
    struct domain *d = lease->group;
    struct capability *cap;
    if ((r = lookup(lease->services, d->id, handle, &cap)) < 0)
        return r;
    *contains = cap->domain == d;
    return 0;
}
int gb_services_owner_watch_drain(const struct gb_service_owner_lease *lease,
                                  const struct gb_service_drain_watch *watch)
{
    int r = owner_lease(lease);
    if (r || !watch || !watch->notify)
        return r ? r : -EINVAL;
    if (lease->shared)
        return -EPERM;
    struct domain *d = lease->group;
    if (d->phase == DOMAIN_ACTIVE)
        return -EINVAL;
    if (d->phase == DOMAIN_DRAINING && !d->live)
        return 1;
    if (d->drain_watch)
        return -EBUSY;
    d->drain_watch = watch;
    return 0;
}
int gb_services_owner_release(struct gb_service_owner_lease *lease)
{
    int r = owner_lease(lease);
    if (r < 0)
        return r;
    struct domain *d = lease->group;
    if (lease->shared)
        --d->observers;
    else {
        d->held = false;
        if (d->phase != DOMAIN_ACTIVE) {
            d->drain_watch = nullptr;
        }
    }
    domain_maybe_free(lease->services, d);
    *lease = (struct gb_service_owner_lease){};
    return 0;
}
int gb_services_revoke_owner(struct gb_services *services, uint64_t owner)
{
    int result = owned(services);
    if (result < 0)
        return result;
    struct domain *d = domain_find(services, owner);
    if (!d)
        return 0;
    /* This is the authority linearization point. Older groups remain revoked
     * even if a later grant uses the same external numeric owner. */
    revoke_domain(services, d);
    return 0;
}
int gb_services_progress(struct gb_services *services)
{
    int result = owned(services), first = 0;
    if (result < 0)
        return result;
    if (services->clock) {
        result = gb_clock_queue_progress(services->clock);
        if (result)
            first = result;
    }
    if (services->pacing) {
        result = gb_pacing_progress(services->pacing, service_turn_steps);
        if (result < 0 && !first)
            first = result;
    }
    uint64_t now = 0;
    if (services->retry_at || services->network_first) {
        result = gb_sys_monotonic(&now);
        if (result < 0)
            return result;
        if (services->retry_at && now >= services->retry_at) {
            services->retry_at = 0;
            if (services->retry_delay < 64'000'000)
                services->retry_delay *= 2;
        }
    }
    uint64_t retries = services->retry_at ? 0 : services->pending_cancels;
    for (uint32_t step = 0; step < service_turn_steps; ++step) {
        bool retry = retries && services->cancel_head != none && !services->retry_at;
        bool network = services->network_head ||
                       (services->network_first && services->network_first->deadline <= now);
        bool old = retry || services->pending_owner_head;
        bool clock = gb_clock_queue_ready(services->clock);
        bool frame = services->frame_head || gb_pacing_offers(services->pacing);
        bool image = services->image_head;
        if (!old && !network && !clock && !frame && !image)
            break;
        if (image && (!(old || network || clock || frame) || services->image_turn)) {
            result = image_step(services);
            services->image_turn = false;
            if (result < 0 && !first)
                first = result;
            continue;
        }
        services->image_turn = true;
        if (frame && (!(old || network || clock) || services->frame_turn)) {
            result = frame_step(services);
            services->frame_turn = false;
            if (result < 0 && !first)
                first = result;
            continue;
        }
        services->frame_turn = true;
        if (clock && (!(old || network) || services->clock_turn)) {
            result = clock_step(services);
            services->clock_turn = false;
            if (result < 0 && !first)
                first = result;
            continue;
        }
        services->clock_turn = true;
        if (network && (!old || services->network_turn)) {
            result = network_step(services, now);
            services->network_turn = false;
        } else if (retry && (!services->pending_owner_head || services->retry_first)) {
            --retries;
            struct capability *cap = at(services, services->cancel_head);
            /* Move before attempting; a failed request cannot starve its
             * neighbors. This turn tries each preexisting retry at most once. */
            if (cap->next != none) {
                services->cancel_head = cap->next;
                at(services, cap->next)->previous = none;
                cap->previous = services->cancel_tail;
                cap->next = none;
                at(services, services->cancel_tail)->next = (uint32_t)cap->handle;
                services->cancel_tail = (uint32_t)cap->handle;
            }
            result = cancel_target(cap);
            services->retry_first = false;
            services->network_turn = true;
        } else {
            struct domain *d = services->pending_owner_head;
            uint32_t index = d->head;
            if (d->pending_next) {
                owner_dequeue(services, d);
                owner_enqueue(services, d);
            }
            struct capability *cap = at(services, index);
            result = gb_services_revoke(services, d->id, cap->handle);
            services->retry_first = true;
            services->network_turn = true;
        }
        if (result < 0 && !first)
            first = result;
    }
    return first;
}
static void service_result(const struct capability *cap, struct gb_service_result *result)
{
    *result = (struct gb_service_result){.capability = cap->handle,
                                         .owner = cap->domain->id,
                                         .operation = cap->operation,
                                         .observed_ns = cap->observed,
                                         .kind = cap->kind,
                                         .status = cap->status};
    if (cap->kind == GB_CAP_SNAPSHOT) {
        result->source_id = cap->file.identity;
        if (!cap->status)
            result->bytes = (struct gb_bytes){cap->file.buffer.data, cap->file.buffer.length};
    } else if (gb_capability_storage(cap->kind)) {
        struct gb_block_storage *b = cap->block.storage;
        result->source_id = cap->block.identity;
        if (!cap->status && (b->command == GB_BLOCK_READ || b->command == GB_BLOCK_INFO))
            result->bytes = (struct gb_bytes){b->data, b->length};
    } else if (cap->kind == GB_CAP_CLOCK) {
        result->source_id = cap->services->clock_epoch;
        if (!cap->status)
            result->bytes = (struct gb_bytes){cap->clock->result, cap->clock->result_length};
    } else if (cap->kind == GB_CAP_FRAME) {
        frame_result(cap, result);
    } else if (cap->kind == GB_CAP_IMAGE) {
        image_result(cap, result);
    } else if (gb_capability_network(cap->kind)) {
        struct gb_service_grant info = {0};
        network_describe(cap, &info, nullptr);
        result->source_id = info.source;
        result->bytes = cap->network.result;
    }
}
static int match_result(struct capability *cap, const struct gb_service_result *event)
{
    if (cap->domain->id != event->owner || cap->handle != event->capability ||
        cap->operation != event->operation)
        return -ESTALE;
    struct gb_service_result expected;
    service_result(cap, &expected);
    return event->kind == expected.kind && event->observed_ns == expected.observed_ns &&
                   event->source_id == expected.source_id && event->status == expected.status &&
                   event->bytes.data == expected.bytes.data &&
                   event->bytes.length == expected.bytes.length
               ? 0
               : -EPROTO;
}
int gb_services_validate_result(struct gb_services *s, const struct gb_service_result *event)
{
    if (!event)
        return -EINVAL;
    struct capability *cap;
    int r = lookup(s, event->owner, event->capability, &cap);
    return r ? r : cap->phase != DELIVERED ? -ESTALE : match_result(cap, event);
}
int gb_services_parked_head(const struct gb_service_owner_lease *lease,
                            struct gb_service_result *out)
{
    int r = owner_lease(lease);
    if (r || !out)
        return r ? r : -EINVAL;
    struct domain *d = lease->group;
    if (d->blocked_tail == none)
        return 0;
    struct capability *head = at(lease->services, at(lease->services, d->blocked_tail)->next);
    service_result(head, out);
    return 1;
}
int gb_services_claim_parked(const struct gb_service_owner_lease *lease,
                             const struct gb_service_result *event)
{
    int r = owner_lease(lease);
    if (r || !event)
        return r ? r : -EINVAL;
    struct domain *d = lease->group;
    if (d->blocked_tail == none)
        return -ESTALE;
    struct capability *head = at(lease->services, at(lease->services, d->blocked_tail)->next);
    if ((r = match_result(head, event)))
        return r;
    unlink_parked(head);
    head->phase = DELIVERED;
    return 0;
}
int gb_services_next(struct gb_services *services, struct gb_service_result *result)
{
    int error = owned(services);
    if (error < 0 || !result)
        return error < 0 ? error : -EINVAL;
    if (services->ready_head == none)
        return 0;
    struct capability *cap = at(services, services->ready_head);
    services->ready_head = cap->next;
    if (services->ready_head == none)
        services->ready_tail = none;
    --services->ready;
    cap->phase = DELIVERED;
    service_result(cap, result);
    return 1;
}
int gb_services_ack(struct gb_services *services, uint64_t owner, gb_capability capability,
                    uint64_t operation)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0)
        return result;
    if (cap->operation != operation)
        return -ESTALE;
    if (cap->phase != DELIVERED)
        return -EBUSY;
    if (gb_capability_network(cap->kind)) {
        result = network_ack(cap);
        if (result)
            return result;
    }
    cap->phase = IDLE;
    --services->operations;
    if (gb_capability_network(cap->kind) && revoked(cap))
        return gb_services_revoke(services, owner, capability);
    if (cap->kind == GB_CAP_FRAME && revoked(cap))
        return frame_revoke(cap);
    if (cap->kind == GB_CAP_IMAGE && revoked(cap))
        return image_revoke(cap);
    if (revoked(cap))
        return release(cap);
    return 0;
}
int gb_services_defer(struct gb_services *services, uint64_t owner, gb_capability capability,
                      uint64_t operation)
{
    struct capability *cap;
    int result = lookup(services, owner, capability, &cap);
    if (result < 0)
        return result;
    if (cap->operation != operation)
        return -ESTALE;
    if (cap->phase != DELIVERED)
        return -EBUSY;
    struct domain *d = cap->domain;
    uint32_t index = (uint32_t)cap->handle;
    if (d->blocked_tail == none)
        cap->next = cap->previous = index;
    else {
        struct capability *tail = at(services, d->blocked_tail);
        cap->next = tail->next;
        cap->previous = d->blocked_tail;
        at(services, tail->next)->previous = index;
        tail->next = index;
    }
    d->blocked_tail = index;
    cap->phase = DEFERRED;
    ++services->deferred;
    return 0;
}
int gb_services_resume(const struct gb_service_owner_lease *lease, uint32_t budget,
                       uint32_t *resumed, bool *pending)
{
    int r = owner_lease(lease);
    if (r || !resumed || !pending)
        return r ? r : -EINVAL;
    struct domain *d = lease->group;
    uint32_t count = 0;
    while (count < budget && d->blocked_tail != none) {
        struct capability *head = at(lease->services, at(lease->services, d->blocked_tail)->next);
        unpark(head);
        ++count;
    }
    *resumed = count;
    *pending = d->blocked_tail != none;
    return 0;
}
int gb_services_stats(const struct gb_services *services, struct gb_service_stats *stats)
{
    int result = owned(services);
    if (result < 0 || !stats)
        return result < 0 ? result : -EINVAL;
    *stats = (struct gb_service_stats){
        .capabilities = services->live,
        .operations = services->operations,
        .ready = services->ready,
        .pending_owners = services->pending_owners,
        .pending_cancels = services->pending_cancels,
        .deferred = services->deferred,
        .stream_jobs = services->network_ready_count,
        .stream_retries = services->network_retry_count,
        .frame_jobs = services->frame_queued,
        .image_jobs = services->image_queued,
        .clock_pending = services->clock && !gb_clock_queue_idle(services->clock),
        .retry_error =
            services->retry_error ? services->retry_error : services->network_retry_error,
        .next_progress_ns = services->pending_owner_head ? 0
                            : services->pending_cancels  ? services->retry_at
                                                         : UINT64_MAX,
        .retained_bytes =
            (uint64_t)services->chunks_count * CHUNK_SIZE * sizeof(struct capability) +
            (uint64_t)services->chunks_capacity * sizeof(*services->chunks) +
            services->domains * sizeof(struct domain) + services->buffer_bytes};
    uint64_t network = network_deadline(services);
    if (network < stats->next_progress_ns)
        stats->next_progress_ns = network;
    if (services->frame_head || services->image_head || gb_pacing_runnable(services->pacing))
        stats->next_progress_ns = 0;
    if (services->clock)
        return gb_clock_queue_wait_deadline(services->clock, stats->next_progress_ns,
                                            &stats->next_progress_ns);
    return 0;
}
int gb_services_destroy(struct gb_services **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_services *services = *handle;
    if (!services)
        return 0;
    int result = owned(services);
    if (result < 0)
        return result;
    if (services->live || services->operations || services->domains || services->pending_cancels ||
        services->deferred || services->pending_owner_head || !RB_EMPTY(&services->owners) ||
        services->network_head || !RB_EMPTY(&services->network_retries) || services->image_head)
        return -EBUSY;
    result = gb_clock_queue_destroy(&services->clock);
    if (result && services->clock)
        return result;
    for (uint32_t i = 0; i < services->chunks_count; ++i)
        free(services->chunks[i]);
    free(services->chunks);
    free(services);
    *handle = nullptr;
    return result;
}
int gb_services_wait_deadline(const struct gb_services *services, uint64_t upper_bound,
                              uint64_t *deadline)
{
    int result = owned(services);
    if (result < 0 || !deadline)
        return result < 0 ? result : -EINVAL;
    uint64_t next = services->pending_owner_head ? 0
                    : services->pending_cancels  ? services->retry_at
                                                 : UINT64_MAX;
    uint64_t network = network_deadline(services);
    if (network < next)
        next = network;
    if (services->frame_head || services->image_head || gb_pacing_runnable(services->pacing))
        next = 0;
    *deadline = next < upper_bound ? next : upper_bound;
    return services->clock ? gb_clock_queue_wait_deadline(services->clock, *deadline, deadline) : 0;
}

int gb_services__lookup(struct gb_services *services, uint64_t owner, gb_capability handle,
                        struct capability **out)
{
    return lookup(services, owner, handle, out);
}

struct domain *gb_services__domain_find(struct gb_services *s, uint64_t id)
{
    return domain_find(s, id);
}

void gb_services__revoke_domain(struct gb_services *services, struct domain *d)
{
    revoke_domain(services, d);
}

void gb_services__network_unqueue(struct network_job *job)
{
    network_unqueue(job);
}

void gb_services__network_queue(struct network_job *job)
{
    network_queue(job);
}

void gb_services__network_schedule(struct connection *c, const struct gb_stream_status *status)
{
    network_schedule(c, status);
}

uint64_t gb_services__network_deadline(const struct gb_services *s)
{
    return network_deadline(s);
}

int gb_services__frame_work(struct frame_job *j)
{
    return frame_work(j);
}
