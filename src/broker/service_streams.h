#ifndef GAYBAR_SERVICE_STREAMS_H
#define GAYBAR_SERVICE_STREAMS_H
/* Private service implementation. One owner thread; observers only enqueue. */
#include "net/dial.h"
#include <limits.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

static int network_order(const struct network_job *a, const struct network_job *b)
{
    if (a->deadline != b->deadline)
        return (a->deadline > b->deadline) - (a->deadline < b->deadline);
    return (a->identity > b->identity) - (a->identity < b->identity);
}
RB_GENERATE_STATIC(network_retries, network_job, link.retry, network_order)
static void network_unqueue(struct network_job *job)
{
    struct gb_services *s = job->services;
    if (job->place == NETWORK_READY) {
        --s->network_ready_count;
        if (job->link.queue.previous)
            job->link.queue.previous->link.queue.next = job->link.queue.next;
        else
            s->network_head = job->link.queue.next;
        if (job->link.queue.next)
            job->link.queue.next->link.queue.previous = job->link.queue.previous;
        else
            s->network_tail = job->link.queue.previous;
    } else if (job->place == NETWORK_RETRY) {
        --s->network_retry_count;
        RB_REMOVE(network_retries, &s->network_retries, job);
        if (s->network_first == job)
            s->network_first = RB_MIN(network_retries, &s->network_retries);
        if (!s->network_retry_count)
            s->network_retry_error = 0;
    }
    job->place = NETWORK_NONE;
}
static void network_queue(struct network_job *job)
{
    if (job->place == NETWORK_READY)
        return;
    network_unqueue(job);
    struct gb_services *s = job->services;
    job->place = NETWORK_READY;
    job->link.queue.previous = s->network_tail;
    job->link.queue.next = nullptr;
    if (s->network_tail)
        s->network_tail->link.queue.next = job;
    else
        s->network_head = job;
    s->network_tail = job;
    ++s->network_ready_count;
}
static void network_notify(void *owner)
{
    struct connection *c = owner;
    network_queue(&c->job);
}
static void endpoint_release(struct endpoint *e)
{
    if (--e->references)
        return;
    if (e->first || e->retiring || e->job.place != NETWORK_NONE || e->used != e->allocation)
        abort();
    if (e->target.kind == GB_DIAL_PEER)
        gb_peer_destroy(&e->target.peer);
    else if (e->target.kind == GB_DIAL_PATH && e->target.path.directory >= 0)
        (void)close(e->target.path.directory);
    e->job.services->buffer_bytes -= e->allocation;
    free_sized(e, e->allocation);
}
static void connection_release(struct connection *c)
{
    if (--c->references)
        return;
    struct endpoint *e = c->endpoint;
    network_unqueue(&c->job);
    if (c->stream) {
        int r = gb_stream_destroy(&c->stream);
        if (r)
            abort(); /* References cannot end before native/result retirement. */
    }
    if (c->dial && gb_dial_destroy(&c->dial))
        abort();
    if (c->peer_path_fd >= 0)
        (void)close(c->peer_path_fd);
    if (e->opening == c)
        abort();
    if (e->cursor == c)
        e->cursor = c->next;
    if (c->previous)
        c->previous->next = c->next;
    else
        e->first = c->next;
    if (c->next)
        c->next->previous = c->previous;
    --e->connections;
    e->used -= sizeof(*c) + c->stream_bytes + c->dial_reserved;
    c->job.services->buffer_bytes -= sizeof(*c) + c->stream_bytes + c->dial_bytes;
    if (e->opening && e->opening != c)
        network_queue(&e->opening->job);
    free_sized(c, sizeof(*c));
    endpoint_release(e);
}
static unsigned connection_direction(enum gb_capability_kind kind)
{
    return kind == GB_CAP_STREAM_READ    ? GB_STREAM_READ
           : kind == GB_CAP_STREAM_WRITE ? GB_STREAM_WRITE
                                         : GB_STREAM_CONNECT;
}
static bool network_revoked(const struct capability *cap)
{
    if (!cap->network.owner)
        return false;
    if (cap->kind == GB_CAP_ENDPOINT)
        return !((struct endpoint *)cap->network.owner)->active;
    const struct connection *c = cap->network.owner;
    return c->closing || !c->endpoint->active;
}
static void network_release(struct capability *cap)
{
    if (!cap->network.owner)
        return;
    if (cap->kind == GB_CAP_ENDPOINT) {
        struct endpoint *e = cap->network.owner;
        if (e->opening)
            abort();
        e->cap = nullptr;
        endpoint_release(e);
    } else {
        struct connection *c = cap->network.owner;
        c->caps[connection_direction(cap->kind)] = nullptr;
        connection_release(c);
    }
    cap->network.owner = nullptr;
}
static int connection_stop(struct connection *c)
{
    c->closing = true;
    int r = c->stream ? gb_stream_stop(c->stream, -ECANCELED) : 0;
    int dial = c->dial ? gb_dial_stop(c->dial, -ECANCELED) : 0;
    if (c->peer_path_fd >= 0) {
        (void)close(c->peer_path_fd);
        c->peer_path_fd = -1;
    }
    network_queue(&c->job);
    return r ? r : dial;
}
static int network_revoke(struct capability *cap)
{
    if (cap->kind == GB_CAP_ENDPOINT) {
        struct endpoint *e = cap->network.owner;
        if (e->active) {
            e->active = false;
            e->cursor = e->first;
            e->retiring = true;
            ++e->references;
            network_queue(&e->job);
        }
        if (cap->phase == IDLE)
            return release(cap);
        if (cap->phase == ACTIVE && e->opening)
            return connection_stop(e->opening);
        return 0;
    }
    struct connection *c = cap->network.owner;
    if (cap->phase == IDLE && c->closed)
        return release(cap);
    if (cap->phase == IDLE)
        cap->phase = WAIT_RESOURCE;
    return connection_stop(c);
}
static int network_cancel(struct capability *cap)
{
    if (cap->kind == GB_CAP_ENDPOINT) {
        struct endpoint *e = cap->network.owner;
        cap->flags |= CANCELLED;
        return connection_stop(e->opening);
    }
    if (cap->kind == GB_CAP_STREAM_CLOSE)
        return -EALREADY; /* Closing cannot be undone. */
    struct connection *c = cap->network.owner;
    return gb_stream_cancel(c->stream, (enum gb_stream_direction)connection_direction(cap->kind),
                            cap->operation);
}
static void network_describe(const struct capability *cap, struct gb_service_grant *out,
                             gb_capability *root)
{
    const struct endpoint *e;
    if (cap->kind == GB_CAP_ENDPOINT) {
        e = cap->network.owner;
        out->source = e->source;
        out->limit = e->options.connections;
        out->result_limit = e->options.receive_bytes > 32 ? e->options.receive_bytes : 32;
    } else {
        const struct connection *c = cap->network.owner;
        e = c->endpoint;
        out->source = c->job.identity;
        if (cap->kind == GB_CAP_STREAM_READ)
            out->result_limit = (uint32_t)(out->limit = e->options.receive_bytes);
        else if (cap->kind == GB_CAP_STREAM_WRITE) {
            out->limit = e->options.send_bytes;
            out->result_limit = 8;
        }
    }
    if (root)
        *root = e->job.identity;
}
static int network_ack(struct capability *cap)
{
    if (cap->kind == GB_CAP_ENDPOINT) {
        struct endpoint *e = cap->network.owner;
        struct connection *c = e->opening;
        if (!c || !c->open_operation)
            return -EPROTO;
        int r = c->stream ? gb_stream_ack(c->stream, GB_STREAM_CONNECT, c->open_operation) : 0;
        if (r)
            return r;
        e->opening = nullptr;
        connection_release(c);
    } else if (cap->kind != GB_CAP_STREAM_CLOSE) {
        struct connection *c = cap->network.owner;
        int r = gb_stream_ack(c->stream, (enum gb_stream_direction)connection_direction(cap->kind),
                              cap->operation);
        if (r)
            return r;
        network_queue(&c->job);
    }
    cap->network.result = (struct gb_bytes){0};
    return 0;
}
static void connection_account(struct connection *c)
{
    struct gb_stream_status status = {};
    struct gb_dial_status dial = {};
    if ((c->stream && gb_stream_status(c->stream, &status)) ||
        (c->dial && gb_dial_status(c->dial, &dial)))
        abort();
    size_t previous = c->stream_bytes + c->dial_reserved, next = status.allocation + dial.reserved;
    c->endpoint->used = c->endpoint->used - previous + next;
    c->job.services->buffer_bytes = c->job.services->buffer_bytes - c->stream_bytes -
                                    c->dial_bytes + status.allocation + dial.allocation;
    c->stream_bytes = status.allocation;
    c->dial_bytes = dial.allocation;
    c->dial_reserved = dial.reserved;
    if (next < previous && c->endpoint->opening && c->endpoint->opening != c)
        network_queue(&c->endpoint->opening->job);
}
static void network_active(struct capability *cap, uint64_t operation)
{
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->status = 0;
    cap->observed = 0;
    cap->network.result = (struct gb_bytes){0};
    cap->flags &= (uint16_t)~CANCELLED;
    ++cap->services->operations;
}
int gb_services_grant_target(struct gb_services *s, uint64_t owner,
                             const struct gb_dial_target *target, uint64_t source,
                             const struct gb_endpoint_options *o,
                             const struct gb_endpoint_resolution *resolution, gb_capability *out)
{
    int r = owned(s);
    if (r || !out || !o || !target || target->kind > GB_DIAL_PATH || !source || !o->connections ||
        !o->connect_timeout_ns || !o->receive_bytes || !o->send_bytes ||
        o->socket_receive_bytes > INT_MAX || o->socket_send_bytes > INT_MAX)
        return r ? r : -EINVAL;
    *out = 0;
    const char *name = nullptr;
    size_t name_bytes = 0, executable_bytes = 0;
    if (target->kind == GB_DIAL_HOST) {
        if (!resolution || !resolution->epochs || !resolution->executable ||
            !*resolution->executable || resolution->attempt_delay_ns < 10'000'000 ||
            !resolution->limits.artifact_bytes || resolution->limits.artifact_bytes > SIZE_MAX ||
            resolution->limits.max_input_bytes < 5 ||
            resolution->limits.max_output_bytes < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES ||
            !target->host.name.data || !target->host.name.length || !target->host.port ||
            target->host.name.length > resolution->limits.max_input_bytes - 4 ||
            memchr(target->host.name.data, 0, target->host.name.length))
            return -EINVAL;
        name = (const char *)target->host.name.data;
        name_bytes = (size_t)target->host.name.length + 1;
        executable_bytes = strlen(resolution->executable) + 1;
    } else if (target->kind == GB_DIAL_PATH) {
        if (!target->path.name || !*target->path.name || o->no_delay ||
            (target->path.directory < 0 && target->path.name[0] != '/'))
            return -EINVAL;
        name = target->path.name;
        name_bytes = strlen(name) + 1;
    } else {
        uint32_t length = target->peer.address_bytes;
        sa_family_t family = target->peer.address.ss_family;
        if (target->peer.path_fd >= 0) {
            if (o->no_delay)
                return -EINVAL;
        } else if (length < sizeof(sa_family_t) || length > sizeof(struct sockaddr_storage) ||
                   (family == AF_INET && length != sizeof(struct sockaddr_in)) ||
                   (family == AF_INET6 && length != sizeof(struct sockaddr_in6)) ||
                   (family == AF_UNIX && (length <= offsetof(struct sockaddr_un, sun_path) ||
                                          length > sizeof(struct sockaddr_un) || o->no_delay ||
                                          ((const uint8_t *)&target->peer.address)[offsetof(
                                              struct sockaddr_un, sun_path)])) ||
                   (family != AF_UNIX && family != AF_INET && family != AF_INET6))
            return -EINVAL;
    }
    struct gb_stream_options stream = {.receive_bytes = o->receive_bytes,
                                       .send_bytes = o->send_bytes};
    struct gb_dial_options dial = {.stream = stream};
    if (target->kind == GB_DIAL_HOST)
        dial.lookup = resolution->limits;
    size_t bytes, endpoint_bytes;
    r = target->kind == GB_DIAL_PEER && target->peer.path_fd < 0
            ? gb_stream_initial_allocation(&stream, &bytes)
            : gb_dial_initial_reservation(target->kind, &dial, &bytes);
    if (r || ckd_add(&endpoint_bytes, sizeof(struct endpoint), name_bytes) ||
        ckd_add(&endpoint_bytes, endpoint_bytes, executable_bytes) ||
        (target->kind == GB_DIAL_HOST &&
         ckd_add(&endpoint_bytes, endpoint_bytes, sizeof(*resolution))) ||
        ckd_add(&bytes, bytes, endpoint_bytes) || ckd_add(&bytes, bytes, sizeof(struct connection)))
        return r ? r : -EOVERFLOW;
    if (bytes > o->allocation_bytes)
        return -ENOSPC;
    struct endpoint *e = malloc(endpoint_bytes);
    if (!e)
        return -ENOMEM;
    *e = (struct endpoint){.target = *target,
                           .allocation = endpoint_bytes,
                           .used = endpoint_bytes,
                           .options = *o,
                           .source = source,
                           .references = 1,
                           .active = true};
    char *tail = (void *)(e + 1);
    if (target->kind == GB_DIAL_HOST) {
        e->resolution = (void *)tail;
        *e->resolution = *resolution;
        tail += sizeof(*resolution);
        e->target.host.name.data = (void *)tail;
    } else if (target->kind == GB_DIAL_PATH)
        e->target.path.name = tail;
    if (name_bytes) {
        memcpy(tail, name, name_bytes - 1);
        tail[name_bytes - 1] = 0;
        tail += name_bytes;
    }
    if (executable_bytes) {
        memcpy(tail, resolution->executable, executable_bytes);
        e->resolution->executable = tail;
    }
    int original = target->kind == GB_DIAL_PATH   ? target->path.directory
                   : target->kind == GB_DIAL_PEER ? target->peer.path_fd
                                                  : -1;
    int copy = original >= 0 ? fcntl(original, F_DUPFD_CLOEXEC, 3) : -1;
    if (original >= 0 && copy < 0) {
        r = -errno;
        free(e);
        return r;
    }
    if (target->kind == GB_DIAL_PATH)
        e->target.path.directory = copy;
    else if (target->kind == GB_DIAL_PEER)
        e->target.peer.path_fd = copy;
    struct capability *cap;
    r = allocate(s, owner, GB_CAP_ENDPOINT, &cap);
    if (r) {
        if (copy >= 0)
            (void)close(copy);
        free(e);
        return r;
    }
    e->job = (struct network_job){.services = s, .kind = ENDPOINT_JOB, .identity = cap->handle};
    e->cap = cap;
    cap->network.owner = e;
    s->buffer_bytes += endpoint_bytes;
    *out = cap->handle;
    return 0;
}
int gb_services_grant_endpoint(struct gb_services *s, uint64_t owner,
                               const struct sockaddr *address, uint32_t length, uint64_t source,
                               const struct gb_endpoint_options *options, gb_capability *out)
{
    if (!address || length < sizeof(sa_family_t) || length > sizeof(struct sockaddr_storage))
        return -EINVAL;
    struct gb_dial_target target = {.kind = GB_DIAL_PEER,
                                    .peer = {.address_bytes = length, .path_fd = -1}};
    memcpy(&target.peer.address, address, length);
    char name[sizeof(((struct sockaddr_un *)nullptr)->sun_path) + 1];
    int directory = -1;
    sa_family_t family;
    memcpy(&family, address, sizeof(family));
    const char *unix_name = (const char *)address + offsetof(struct sockaddr_un, sun_path);
    if (family == AF_UNIX && length > offsetof(struct sockaddr_un, sun_path) &&
        length <= sizeof(struct sockaddr_un) && unix_name[0]) {
        size_t n = length - offsetof(struct sockaddr_un, sun_path);
        memcpy(name, unix_name, n);
        name[n] = 0;
        if (name[0] != '/') {
            directory = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (directory < 0)
                return -errno;
        }
        target = (struct gb_dial_target){.kind = GB_DIAL_PATH, .path = {name, directory, 0}};
    }
    int r = gb_services_grant_target(s, owner, &target, source, options, nullptr, out);
    if (directory >= 0)
        (void)close(directory);
    return r;
}
int gb_services_stream_open_peer(struct gb_services *s, uint64_t owner, gb_capability endpoint,
                                 gb_capability peer, uint64_t operation)
{
    struct capability *cap;
    int r = lookup(s, owner, endpoint, &cap);
    if (r || (r = admit(cap, GB_CAP_ENDPOINT, operation)))
        return r;
    struct endpoint *e = cap->network.owner;
    struct gb_dial_target target = e->target;
    if (peer) {
        struct capability *control;
        r = lookup(s, owner, peer, &control);
        if (r)
            return r;
        if (control->kind != GB_CAP_STREAM_CLOSE || revoked(control))
            return -EPERM;
        struct connection *origin = control->network.owner;
        if (origin->endpoint != e)
            return -EPERM;
        if (!origin->published || origin->closing)
            return -ENOTCONN;
        target = (struct gb_dial_target){.kind = GB_DIAL_PEER,
                                         .peer = {.path_fd = origin->peer_path_fd}};
        r = gb_stream_address(origin->stream, &target.peer.address, &target.peer.address_bytes);
        if (r)
            return r;
    }
    if (e->connections == e->options.connections)
        return -ENOSPC;
    uint64_t now, end;
    r = gb_sys_monotonic(&now);
    if (r || ckd_add(&end, now, e->options.connect_timeout_ns))
        return r ? r : -EOVERFLOW;
    struct gb_stream_options options = {.owner = owner,
                                        .connect_operation = operation,
                                        .deadline_ns = end,
                                        .receive_bytes = e->options.receive_bytes,
                                        .send_bytes = e->options.send_bytes,
                                        .socket_receive_bytes = e->options.socket_receive_bytes,
                                        .socket_send_bytes = e->options.socket_send_bytes,
                                        .no_delay = e->options.no_delay};
    struct gb_dial_options dial = {.stream = options};
    if (e->resolution) {
        dial.resolver = e->resolution->executable;
        dial.epochs = e->resolution->epochs;
        dial.lookup = e->resolution->limits;
        dial.attempt_delay_ns = e->resolution->attempt_delay_ns;
    }
    bool direct = target.kind == GB_DIAL_PEER && target.peer.path_fd < 0;
    size_t bytes;
    r = direct ? gb_stream_initial_allocation(&options, &bytes)
               : gb_dial_initial_reservation(target.kind, &dial, &bytes);
    if (r || ckd_add(&bytes, bytes, sizeof(struct connection)))
        return r ? r : -EOVERFLOW;
    if (bytes > e->options.allocation_bytes - e->used)
        return -ENOSPC;
    struct connection *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    *c = (struct connection){.job = {.services = s, .kind = CONNECTION_JOB},
                             .endpoint = e,
                             .references = 1,
                             .peer_path_fd = -1,
                             .next = e->first};
    if (c->next)
        c->next->previous = c;
    e->first = c;
    ++e->references;
    ++e->connections;
    e->used += sizeof(*c);
    s->buffer_bytes += sizeof(*c);
    static constexpr enum gb_capability_kind kinds[] = {GB_CAP_STREAM_CLOSE, GB_CAP_STREAM_READ,
                                                        GB_CAP_STREAM_WRITE};
    for (unsigned i = 0; !r && i < 3; ++i) {
        r = allocate(s, owner, kinds[i], &c->caps[i]);
        if (!r) {
            c->caps[i]->network.owner = c;
            ++c->references;
        }
    }
    if (!r) {
        c->job.identity = c->caps[0]->handle;
        options.generation = c->job.identity;
        dial.stream = options;
        if (direct)
            r = gb_stream_start(&c->stream, s->reactor,
                                (const struct sockaddr *)&target.peer.address,
                                target.peer.address_bytes, &options);
        else
            r = gb_dial_start(&c->dial, s->reactor, &target, &dial,
                              e->options.allocation_bytes - e->used);
    }
    if (r && !c->stream && !c->dial) {
        for (unsigned i = 0; i < 3; ++i)
            if (c->caps[i]) {
                int freed = release(c->caps[i]);
                if (freed)
                    abort();
            }
        connection_release(c);
        return r;
    }
    if (r) {
        int stopped = c->stream ? gb_stream_stop(c->stream, r) : gb_dial_stop(c->dial, r);
        if (stopped)
            abort();
        c->closing = true;
    }
    connection_account(c);
    e->opening = c; /* Its reference survives through the endpoint result ack. */
    network_active(cap, operation);
    int observed = c->stream ? gb_stream_observe(c->stream, network_notify, c)
                             : gb_dial_observe(c->dial, network_notify, c);
    if (observed)
        abort();
    /* Partial native admission is an accepted operation with a later failure. */
    return 0;
}
int gb_services_stream_open(struct gb_services *s, uint64_t owner, gb_capability endpoint,
                            uint64_t operation)
{
    return gb_services_stream_open_peer(s, owner, endpoint, 0, operation);
}
int gb_services_stream_read(struct gb_services *s, uint64_t owner, gb_capability handle,
                            uint64_t operation)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r || (r = admit(cap, GB_CAP_STREAM_READ, operation)))
        return r;
    struct connection *c = cap->network.owner;
    if (!c->published)
        return -ENOTCONN;
    r = gb_stream_read(c->stream, operation);
    if (!r)
        network_active(cap, operation);
    return r;
}
int gb_services_stream_write_prepare(struct gb_services *s, uint64_t owner, gb_capability handle,
                                     uint64_t operation, uint32_t bytes)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r || (r = admit(cap, GB_CAP_STREAM_WRITE, operation)))
        return r;
    struct connection *c = cap->network.owner;
    if (!c->published)
        return -ENOTCONN;
    struct endpoint *e = c->endpoint;
    r = gb_stream_write_prepare(c->stream, operation, bytes,
                                e->options.allocation_bytes - e->used + c->stream_bytes);
    connection_account(c); /* A rejected growth may have released dead spare capacity. */
    if (!r)
        network_active(cap, operation);
    return r;
}
int gb_services_stream_write_part(struct gb_services *s, uint64_t owner, gb_capability handle,
                                  uint64_t operation, struct gb_bytes bytes)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r)
        return r;
    if (cap->kind != GB_CAP_STREAM_WRITE)
        return -EPERM;
    if (cap->operation != operation)
        return -ESTALE;
    if (revoked(cap) || cap->phase != ACTIVE)
        return -ECANCELED;
    struct connection *c = cap->network.owner;
    return gb_stream_write_part(c->stream, operation, bytes);
}
int gb_services_stream_write(struct gb_services *s, uint64_t owner, gb_capability handle,
                             uint64_t operation, struct gb_bytes bytes)
{
    if (bytes.length && !bytes.data)
        return -EINVAL;
    int r = gb_services_stream_write_prepare(s, owner, handle, operation, bytes.length);
    if (!r && bytes.length) {
        r = gb_services_stream_write_part(s, owner, handle, operation, bytes);
        if (r)
            abort();
    }
    return r;
}
int gb_services_stream_close(struct gb_services *s, uint64_t owner, gb_capability handle,
                             uint64_t operation)
{
    struct capability *cap;
    int r = lookup(s, owner, handle, &cap);
    if (r || (r = admit(cap, GB_CAP_STREAM_CLOSE, operation)))
        return r;
    struct connection *c = cap->network.owner;
    if (!c->published)
        return -ENOTCONN;
    network_active(cap, operation);
    r = connection_stop(c);
    if (r)
        c->close_error = r;
    return 0;
}
static void network_schedule(struct connection *c, const struct gb_stream_status *status)
{
    network_unqueue(&c->job);
    if (status->runnable)
        network_queue(&c->job);
    else if (status->retry_at) {
        c->job.deadline = status->retry_at;
        c->job.place = NETWORK_RETRY;
        struct gb_services *s = c->job.services;
        if (RB_INSERT(network_retries, &s->network_retries, &c->job))
            abort();
        ++s->network_retry_count;
        s->network_retry_error = status->retry_error;
        if (!s->network_first || network_order(&c->job, s->network_first) < 0)
            s->network_first = &c->job;
    }
}
static int connection_status(struct connection *c, struct gb_stream_status *status)
{
    *status = (struct gb_stream_status){.closed = true};
    int r = c->stream ? gb_stream_status(c->stream, status) : 0;
    if (r)
        return r;
    if (c->dial) {
        struct gb_dial_status dial;
        r = gb_dial_status(c->dial, &dial);
        if (r)
            return r;
        status->closed &= dial.closed;
        status->runnable |= !dial.wake_at;
        if (dial.wake_at && dial.wake_at != UINT64_MAX &&
            (!status->retry_at || dial.wake_at < status->retry_at)) {
            status->retry_at = dial.wake_at;
            status->retry_error = dial.retry_error;
        }
    }
    return 0;
}
static int network_connection_step(struct connection *c)
{
    ++c->references; /* Local execution survives releasing the final capability. */
    struct endpoint *e = c->endpoint;
    int r = 0, first = 0;
    if (!e->active || (e->cap && e->cap->domain->phase != DOMAIN_ACTIVE) || c->closing)
        r = connection_stop(c);
    if (!r && c->dial) {
        r = gb_dial_progress(c->dial, e->options.allocation_bytes - e->used + c->dial_reserved);
        if (r)
            first = r;
        struct gb_dial_result dial;
        int got = gb_dial_next(c->dial, &dial);
        if (got > 0) {
            if (c->open_operation || e->opening != c || c->stream ||
                dial.connected.generation != c->job.identity ||
                dial.connected.operation != e->cap->operation)
                abort();
            c->open_operation = dial.connected.operation;
            c->open_observed = dial.connected.observed_ns;
            c->open_status = dial.connected.status;
            c->stream = dial.stream;
            c->peer_path_fd = dial.peer.path_fd;
            if (c->open_status)
                c->closing = true;
            if (c->stream && gb_stream_observe(c->stream, network_notify, c))
                abort();
        } else if (got < 0 && !first)
            first = got;
        struct gb_dial_status status;
        int queried = gb_dial_status(c->dial, &status);
        if (queried && !first)
            first = queried;
        if (!queried && status.closed && gb_dial_destroy(&c->dial))
            abort();
        connection_account(c);
    }
    if (!r && c->stream)
        r = gb_stream_progress(c->stream);
    if (r)
        first = r;
    struct gb_stream_status status;
    r = connection_status(c, &status);
    if (r) {
        connection_release(c);
        return r;
    }
    c->closed = status.closed;
    if (status.stopping)
        c->closing = true;
    if (status.closed && first)
        c->close_error = first;
    struct gb_stream_result event;
    int got = 0;
    while (c->stream && (got = gb_stream_next(c->stream, &event)) > 0) {
        if (event.generation != c->job.identity)
            abort();
        if (event.direction == GB_STREAM_CONNECT) {
            if (c->open_operation || e->opening != c || event.operation != e->cap->operation)
                abort();
            c->open_operation = event.operation;
            c->open_observed = event.observed_ns;
            c->open_status = event.status;
        } else {
            struct capability *cap = c->caps[event.direction];
            if (!cap || cap->phase != ACTIVE || cap->operation != event.operation)
                abort();
            cap->status = event.status;
            cap->observed = event.observed_ns;
            if (event.direction == GB_STREAM_READ)
                cap->network.result = event.bytes;
            else {
                gb_put_u64(cap->network.inline_result, event.transferred);
                cap->network.result = (struct gb_bytes){cap->network.inline_result, 8};
            }
            publish(cap);
        }
    }
    if (got < 0 && !first)
        first = got;
    if (c->open_operation && e->opening == c && e->cap->phase == ACTIVE) {
        struct capability *cap = e->cap;
        int error = c->open_status;
        if (!error && (c->closing || revoked(cap)))
            error = status.failure ? status.failure : -ECANCELED;
        if (!error || c->closed) {
            cap->status = error;
            cap->observed = c->open_observed;
            if (!error) {
                for (unsigned i = 0; i < 3; ++i)
                    gb_put_u64(c->opened + i * 8, c->caps[i]->handle);
                gb_put_u32(c->opened + 24, e->options.receive_bytes);
                gb_put_u32(c->opened + 28, e->options.send_bytes);
                cap->network.result = (struct gb_bytes){c->opened, sizeof(c->opened)};
                c->published = true;
            }
            publish(cap);
        }
    }
    if (c->closing) {
        for (unsigned i = 0; i < 3; ++i) {
            struct capability *cap = c->caps[i];
            if (!cap)
                continue;
            if (!(cap->flags & REVOKED)) {
                r = gb_services_revoke(c->job.services, cap->domain->id, cap->handle);
                if (r && !first)
                    first = r;
            }
            if (c->closed && cap->kind == GB_CAP_STREAM_CLOSE && cap->phase == ACTIVE) {
                cap->status = c->close_error;
                r = gb_sys_monotonic(&cap->observed);
                if (r && !cap->status)
                    cap->status = r;
                publish(cap);
            } else if (c->closed && cap->phase == WAIT_RESOURCE) {
                r = release(cap);
                if (r && !first)
                    first = r;
            }
        }
    }
    r = connection_status(c, &status);
    if (!r)
        network_schedule(c, &status);
    else if (!first)
        first = r;
    connection_release(c);
    return first;
}
static int network_step(struct gb_services *s, uint64_t now)
{
    struct network_job *job = s->network_head;
    if (s->network_first && s->network_first->deadline <= now && (!job || s->network_due_turn))
        job = s->network_first;
    s->network_due_turn = job->place != NETWORK_RETRY;
    network_unqueue(job);
    if (job->kind == CONNECTION_JOB)
        return network_connection_step((struct connection *)job);
    struct endpoint *e = (struct endpoint *)job;
    int r = 0;
    if (e->cursor) {
        struct connection *c = e->cursor;
        e->cursor = c->next;
        r = connection_stop(c);
    }
    if (e->cursor)
        network_queue(job);
    else {
        e->retiring = false;
        endpoint_release(e);
    }
    return r;
}
static uint64_t network_deadline(const struct gb_services *s)
{
    return s->network_head ? 0 : s->network_first ? s->network_first->deadline : UINT64_MAX;
}
#endif
