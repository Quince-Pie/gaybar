#include "dial_internal.h"
#include "reactor/syscalls.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

static constexpr enum gb_dial_stage START_LOOKUP = GB_DIAL_STAGE_START_LOOKUP;
static constexpr enum gb_dial_stage LOOKUP = GB_DIAL_STAGE_LOOKUP;
static constexpr enum gb_dial_stage OPEN_PATH = GB_DIAL_STAGE_OPEN_PATH;
static constexpr enum gb_dial_stage WAIT_OPEN = GB_DIAL_STAGE_WAIT_OPEN;
static constexpr enum gb_dial_stage STAT_PATH = GB_DIAL_STAGE_STAT_PATH;
static constexpr enum gb_dial_stage WAIT_STAT = GB_DIAL_STAGE_WAIT_STAT;
static constexpr enum gb_dial_stage PATH_READY = GB_DIAL_STAGE_PATH_READY;
static constexpr enum gb_dial_stage DIALING = GB_DIAL_STAGE_DIALING;
static constexpr enum gb_dial_stage FINISH = GB_DIAL_STAGE_FINISH;
static constexpr enum gb_dial_place NONE = GB_DIAL_PLACE_NONE;
static constexpr enum gb_dial_place READY = GB_DIAL_PLACE_READY;
static constexpr enum gb_dial_place RETRY = GB_DIAL_PLACE_RETRY;
#define attempt gb_dial_attempt
static thread_local unsigned char dial_owner;

const void *gb_dial__owner_cookie(void)
{
    return &dial_owner;
}
static int owned(const struct gb_dial *d)
{
    return !d ? -EINVAL : d->owner != &dial_owner ? -EXDEV : d->notifying ? -EBUSY : 0;
}
static void changed(struct gb_dial *d)
{
    if (d->notify) {
        d->notifying = true;
        d->notify(d->notify_context);
        d->notifying = false;
    }
}
int gb_dial_observe(struct gb_dial *d, void (*notify)(void *), void *context)
{
    int r = owned(d);
    if (r)
        return r;
    d->notify = notify;
    d->notify_context = context;
    changed(d);
    return 0;
}
void gb_peer_destroy(struct gb_peer *peer)
{
    if (peer) {
        if (peer->path_fd >= 0)
            (void)close(peer->path_fd);
        *peer = (struct gb_peer){.path_fd = -1};
    }
}
static int peer_path(struct gb_peer *peer, int fd)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int n = snprintf(address.sun_path, sizeof(address.sun_path), "/proc/self/fd/%d", fd);
    if (n < 0 || (size_t)n >= sizeof(address.sun_path))
        return -EOVERFLOW;
    *peer = (struct gb_peer){.path_fd = fd,
                             .address_bytes = (uint32_t)offsetof(struct sockaddr_un, sun_path) +
                                              (uint32_t)n + 1};
    memcpy(&peer->address, &address, sizeof(address));
    return 0;
}
int gb_dial__retry_order(const struct attempt *a, const struct attempt *b)
{
    return a->retry_at != b->retry_at ? (a->retry_at > b->retry_at) - (a->retry_at < b->retry_at)
                                      : (a->order > b->order) - (a->order < b->order);
}
#define retry_order gb_dial__retry_order
RB_GENERATE(gb_dial_attempt_retries, attempt, link.retry, gb_dial__retry_order)
static void unqueue(struct attempt *a)
{
    struct gb_dial *d = a->dial;
    if (a->place == READY) {
        if (a->link.ready.previous)
            a->link.ready.previous->link.ready.next = a->link.ready.next;
        else
            d->ready_head = a->link.ready.next;
        if (a->link.ready.next)
            a->link.ready.next->link.ready.previous = a->link.ready.previous;
        else
            d->ready_tail = a->link.ready.previous;
    } else if (a->place == RETRY) {
        RB_REMOVE(gb_dial_attempt_retries, &d->retries, a);
        if (d->retry_first == a)
            d->retry_first = RB_MIN(gb_dial_attempt_retries, &d->retries);
    }
    a->place = NONE;
}
static void queue(struct attempt *a)
{
    if (a->place == READY)
        return;
    struct gb_dial *d = a->dial;
    unqueue(a);
    a->place = READY;
    a->link.ready.previous = d->ready_tail;
    a->link.ready.next = nullptr;
    if (d->ready_tail)
        d->ready_tail->link.ready.next = a;
    else
        d->ready_head = a;
    d->ready_tail = a;
}
static void attempt_changed(void *context)
{
    struct attempt *a = context;
    queue(a);
    changed(a->dial);
}
static void helper_changed(void *context)
{
    struct gb_dial *d = context;
    d->helper_changed = true;
    changed(d);
}
static bool transient(int r)
{
    return r == -ENOMEM || r == -ENOSPC || r == -EAGAIN || r == -EOVERFLOW;
}
static void retry(struct gb_dial *d, uint64_t now, int error)
{
    d->retry_error = error;
    d->retry_delay = d->retry_delay
                         ? (d->retry_delay < 64'000'000 ? d->retry_delay * 2 : d->retry_delay)
                         : 1'000'000;
    d->retry_at = now > UINT64_MAX - d->retry_delay ? UINT64_MAX : now + d->retry_delay;
}
static int allocation(const struct gb_dial *d, size_t *actual, size_t *reserved)
{
    size_t helper = 0;
    int r = d->resolver ? gb_resolver_allocation(d->resolver, &helper) : 0;
    if (r)
        return r;
    *actual = d->owned_bytes + helper;
    *reserved = d->owned_bytes + (d->resolving ? d->helper_reservation : helper);
    if (!d->stopping && !d->taken) {
        if (!d->receive_committed)
            *reserved += d->options.stream.receive_bytes;
        if (!d->active && !d->all_issued)
            *reserved += d->minimum_attempt;
    }
    return 0;
}
static void release_addresses(struct gb_dial *d)
{
    d->owned_bytes -= d->addresses.storage.capacity;
    gb_resolver_result_destroy(&d->addresses);
}
static void unlink_attempt(struct attempt *a)
{
    struct gb_dial *d = a->dial;
    unqueue(a);
    if (d->cancel_cursor == a)
        d->cancel_cursor = a->next;
    if (a->previous)
        a->previous->next = a->next;
    else
        d->first = a->next;
    if (a->next)
        a->next->previous = a->previous;
    d->owned_bytes -= sizeof(*a) + a->bytes;
    --d->active;
    d->pressure = false;
    free_sized(a, sizeof(*a));
}
int gb_dial_stop(struct gb_dial *d, int reason)
{
    int r = owned(d);
    if (r || reason >= 0 || reason < -4095)
        return r ? r : -EINVAL;
    if (!d->stopping) {
        d->stopping = true;
        d->failure = reason;
        d->ready = false;
        d->cancel_cursor = d->first;
        d->all_issued = true;
        d->pressure = false;
        release_addresses(d);
        changed(d);
    }
    return 0;
}
static int path_event(void *context, const struct gb_io_event *event)
{
    struct gb_dial *d = context;
    int r = owned(d);
    if (r || event->context != d || event->owner != d->options.stream.owner || event->flags)
        return r ? r : -EPROTO;
    if (event->ticket == d->cancel) {
        d->cancel = 0;
        if (event->result < 0 && event->result != -ENOENT && event->result != -EALREADY) {
            d->cancel_sent = false;
            uint64_t now;
            r = gb_sys_monotonic(&now);
            if (!r)
                retry(d, now, event->result);
        }
    } else if (event->ticket == d->io) {
        d->file_error = event->result < 0 ? event->result : 0;
        if (d->stage == WAIT_OPEN) {
            if (event->result >= 0 && !d->stopping)
                r = gb_reactor_take_descriptor(d->reactor, event->owner, event->ticket,
                                               &d->path_fd);
            d->stage = STAT_PATH;
        } else if (d->stage == WAIT_STAT)
            d->stage = PATH_READY;
        else
            return -EPROTO;
        d->io = 0;
    } else
        return -ESTALE;
    int retired = gb_reactor_retire(d->reactor, event->owner, event->ticket);
    if (r || retired)
        d->file_error = r ? r : retired;
    changed(d);
    return 0;
}
int gb_dial_initial_reservation(enum gb_dial_kind kind, const struct gb_dial_options *options,
                                size_t *bytes)
{
    if (!options || !bytes || kind > GB_DIAL_PATH)
        return -EINVAL;
    struct gb_stream_options stream = options->stream;
    stream.defer_receive = true;
    size_t attempt, helper = 0, minimum;
    int r = gb_stream_initial_allocation(&stream, &attempt);
    if (!r && kind == GB_DIAL_HOST)
        r = gb_resolver_storage(options->lookup.max_output_bytes, &helper);
    if (r || ckd_add(&minimum, sizeof(struct gb_dial) + sizeof(struct attempt), attempt) ||
        ckd_add(&minimum, minimum, helper) || ckd_add(&minimum, minimum, stream.receive_bytes))
        return r ? r : -EOVERFLOW;
    *bytes = minimum;
    return 0;
}
int gb_dial_start(struct gb_dial **out, struct gb_reactor *reactor,
                  const struct gb_dial_target *target, const struct gb_dial_options *options,
                  size_t budget)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !target || !options || target->kind > GB_DIAL_PATH || !options->stream.owner ||
        !options->stream.generation || !options->stream.connect_operation ||
        !options->stream.deadline_ns || options->stream.deadline_ns == UINT64_MAX)
        return -EINVAL;
    if (target->kind == GB_DIAL_HOST &&
        (!target->host.name.length || !target->host.name.data || !target->host.port ||
         !options->resolver || !options->epochs || options->attempt_delay_ns < 10'000'000 ||
         options->lookup.max_input_bytes < 5 || !options->lookup.artifact_bytes ||
         options->lookup.artifact_bytes > SIZE_MAX ||
         options->lookup.max_output_bytes < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES ||
         target->host.name.length > options->lookup.max_input_bytes - 4))
        return -EINVAL;
    if (target->kind == GB_DIAL_PATH &&
        (!target->path.name || !*target->path.name ||
         (target->path.directory < 0 && target->path.name[0] != '/')))
        return -EINVAL;
    struct gb_stream_options stream = options->stream;
    stream.defer_receive = true;
    size_t attempt_bytes, helper = 0, minimum;
    int r = gb_stream_initial_allocation(&stream, &attempt_bytes);
    if (!r && target->kind == GB_DIAL_HOST)
        r = gb_resolver_storage(options->lookup.max_output_bytes, &helper);
    if (r || ckd_add(&attempt_bytes, attempt_bytes, sizeof(struct attempt)) ||
        ckd_add(&minimum, sizeof(struct gb_dial), attempt_bytes) ||
        ckd_add(&minimum, minimum, helper) || ckd_add(&minimum, minimum, stream.receive_bytes))
        return r ? r : -EOVERFLOW;
    if (minimum > budget)
        return -ENOSPC;
    struct gb_dial *d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    *d = (struct gb_dial){.sink = {path_event},
                          .owner = &dial_owner,
                          .reactor = reactor,
                          .target = *target,
                          .options = *options,
                          .owned_bytes = sizeof(*d),
                          .helper_reservation = helper,
                          .minimum_attempt = attempt_bytes,
                          .last_limit = budget,
                          .path_fd = -1,
                          .first_error_order = UINT32_MAX,
                          .stage = target->kind == GB_DIAL_HOST   ? START_LOOKUP
                                   : target->kind == GB_DIAL_PATH ? OPEN_PATH
                                                                  : DIALING,
                          .resolving = target->kind == GB_DIAL_HOST,
                          .result = {.peer = {.path_fd = -1}}};
    d->options.stream = stream;
    if (target->kind == GB_DIAL_PEER && target->peer.path_fd >= 0) {
        d->path_fd = fcntl(target->peer.path_fd, F_DUPFD_CLOEXEC, 3);
        if (d->path_fd < 0)
            r = -errno;
        else
            r = peer_path(&d->target.peer, d->path_fd);
    } else if (target->kind == GB_DIAL_PATH && target->path.directory >= 0)
        r = gb_reactor_source_duplicate(reactor, stream.owner, target->path.directory, &d->base);
    if (r) {
        if (d->path_fd >= 0)
            (void)close(d->path_fd);
        free(d);
        return r;
    }
    *out = d;
    return 0;
}
static void candidate_failed(struct gb_dial *d, uint32_t order, int error, uint64_t now)
{
    if (order < d->first_error_order) {
        d->first_error_order = order;
        d->first_error = error;
    }
    /* Definitive failure need not wait out the speculative-attempt delay. */
    d->next_start = now;
}
static int attempt_step(struct attempt *a, uint64_t now)
{
    struct gb_dial *d = a->dial;
    unqueue(a);
    int r = gb_stream_progress(a->stream);
    if (r)
        return r;
    struct gb_stream_result result;
    int got = gb_stream_next(a->stream, &result);
    if (got < 0)
        return got;
    if (got) {
        if (result.direction != GB_STREAM_CONNECT)
            return -EPROTO;
        if (!result.status && !d->stopping && !d->winner && !d->taken &&
            now < d->options.stream.deadline_ns) {
            d->winner = a;
            a->held_connect = true;
            d->result.connected = result;
            d->cancel_cursor = d->first;
            d->all_issued = true;
            release_addresses(d);
        } else {
            r = gb_stream_ack(a->stream, GB_STREAM_CONNECT, result.operation);
            if (r)
                return r;
            candidate_failed(d, a->order, result.status ? result.status : -ECANCELED, now);
            r = gb_stream_stop(a->stream, result.status ? result.status : -ECANCELED);
            if (r)
                return r;
            r = gb_stream_progress(a->stream);
            if (r)
                return r;
        }
    }
    struct gb_stream_status status;
    r = gb_stream_status(a->stream, &status);
    if (r)
        return r;
    if (status.closed && !a->held_connect) {
        r = gb_stream_destroy(&a->stream);
        if (r)
            return r;
        unlink_attempt(a);
        return 0;
    }
    unqueue(a); /* Native progress may have re-enqueued its observer. */
    if (status.runnable)
        queue(a);
    else if (status.retry_at) {
        a->retry_at = status.retry_at;
        a->place = RETRY;
        if (RB_INSERT(gb_dial_attempt_retries, &d->retries, a))
            abort();
        if (!d->retry_first || retry_order(a, d->retry_first) < 0)
            d->retry_first = a;
    }
    return 0;
}
static int start_attempt(struct gb_dial *d, size_t budget, uint64_t now)
{
    struct sockaddr_storage address;
    uint32_t length;
    if (d->target.kind == GB_DIAL_HOST) {
        if (!d->candidate) {
            uint32_t *cursor = &d->cursors[d->family];
            if (*cursor == d->addresses.count) {
                d->family ^= 1;
                if (d->cursors[d->family] == d->addresses.count)
                    d->all_issued = true;
                return 0;
            }
            uint32_t index = (*cursor)++;
            if (d->addresses.addresses.data[(size_t)index * GB_IP_ADDRESS_BYTES] !=
                d->families[d->family])
                return 0;
            d->candidate = index + 1;
        }
        socklen_t n;
        int r = gb_ip_address_decode(
            (struct gb_bytes){d->addresses.addresses.data +
                                  (size_t)(d->candidate - 1) * GB_IP_ADDRESS_BYTES,
                              GB_IP_ADDRESS_BYTES},
            &address, &n);
        if (r)
            return r;
        length = n;
    } else {
        address = d->target.peer.address;
        length = d->target.peer.address_bytes;
    }
    size_t actual, reserved;
    int r = allocation(d, &actual, &reserved);
    if (r)
        return r;
    size_t extra = d->active ? d->minimum_attempt : 0;
    if (reserved > budget || extra > budget - reserved) {
        d->pressure = true;
        return 0;
    }
    struct attempt *a = calloc(1, sizeof(*a));
    if (!a) {
        retry(d, now, -ENOMEM);
        return 0;
    }
    *a = (struct attempt){.dial = d, .order = d->started};
    r = gb_stream_start(&a->stream, d->reactor, (const struct sockaddr *)&address, length,
                        &d->options.stream);
    if (r && !a->stream) {
        free(a);
        if (transient(r)) {
            retry(d, now, r);
            return 0;
        }
        candidate_failed(d, d->started, r, now);
    } else {
        struct gb_stream_status status;
        if (gb_stream_status(a->stream, &status))
            abort();
        a->bytes = status.allocation;
        a->next = d->first;
        if (a->next)
            a->next->previous = a;
        d->first = a;
        ++d->active;
        d->owned_bytes += sizeof(*a) + a->bytes;
        if (gb_stream_observe(a->stream, attempt_changed, a))
            abort();
        d->next_start = now > UINT64_MAX - d->options.attempt_delay_ns
                            ? UINT64_MAX
                            : now + d->options.attempt_delay_ns;
    }
    ++d->started;
    d->candidate = 0;
    d->family ^= 1;
    if (d->target.kind != GB_DIAL_HOST || d->started == d->addresses.count) {
        d->all_issued = true;
        release_addresses(d);
    }
    return 0;
}
static int prepare_winner(struct gb_dial *d, size_t budget)
{
    struct attempt *a = d->winner;
    size_t actual, reserved;
    int r = allocation(d, &actual, &reserved);
    if (r)
        return r;
    if (reserved > budget)
        return -ENOSPC;
    r = gb_stream_prepare_receive(a->stream, a->bytes + d->options.stream.receive_bytes);
    if (r)
        return r;
    struct gb_stream_status status;
    r = gb_stream_status(a->stream, &status);
    if (r)
        return r;
    d->owned_bytes += status.allocation - a->bytes;
    a->bytes = status.allocation;
    d->receive_committed = true;
    r = gb_stream_address(a->stream, &d->result.peer.address, &d->result.peer.address_bytes);
    if (r)
        return r;
    d->result.peer.path_fd = d->path_fd;
    uint64_t now;
    r = gb_sys_monotonic(&now);
    if (r || now >= d->options.stream.deadline_ns)
        return r ? r : -ETIMEDOUT;
    d->ready = true;
    return 0;
}
static int helper_step(struct gb_dial *d)
{
    d->helper_changed = false;
    int r = gb_resolver_progress(d->resolver);
    if (r)
        return r;
    struct gb_resolver_result result;
    int got = gb_resolver_next(d->resolver, &result);
    if (got < 0)
        return got;
    if (got) {
        d->resolving = false;
        if (!result.status && !d->stopping) {
            d->addresses = result;
            d->owned_bytes += result.storage.capacity;
            d->families[0] = result.addresses.data[0];
            d->families[1] = (uint8_t)(10 - d->families[0]);
            d->stage = DIALING;
        } else {
            int reason = result.status ? result.status : -ECANCELED;
            gb_resolver_result_destroy(&result);
            r = gb_dial_stop(d, reason);
            if (r)
                return r;
        }
    }
    struct gb_resolver_status status;
    r = gb_resolver_status(d->resolver, &status);
    if (r)
        return r;
    if (status.closed) {
        if (d->resolving) {
            d->resolving = false;
            r = gb_dial_stop(d, status.fatal ? status.fatal : -ESHUTDOWN);
            if (r)
                return r;
        }
        return gb_resolver_destroy(&d->resolver);
    }
    if ((d->stopping || !d->resolving) && !status.closing)
        return gb_resolver_stop(d->resolver, d->options.stream.deadline_ns);
    if (d->stage == LOOKUP && status.ready && !status.busy && !status.pending && !d->stopping) {
        uint64_t sequence;
        return gb_resolver_submit(d->resolver, d->target.host.name, d->target.host.port,
                                  d->options.stream.deadline_ns, &sequence);
    }
    return 0;
}
static int path_step(struct gb_dial *d)
{
    uint64_t owner = d->options.stream.owner;
    int r = 0;
    if (d->file_error)
        return d->file_error;
    if (d->stage == OPEN_PATH) {
        d->how = (struct open_how){.flags = O_PATH | O_CLOEXEC, .resolve = d->target.path.resolve};
        r = gb_reactor_openat2(d->reactor, owner, d->base, d->target.path.name, &d->how, true, d,
                               &d->io);
        if (!r)
            d->stage = WAIT_OPEN;
    } else if (d->stage == STAT_PATH) {
        if (!d->file_source) {
            r = gb_reactor_source_adopt(d->reactor, owner, d->path_fd, &d->file_source);
            if (r)
                return r;
            d->path_fd = -1;
        }
        r = gb_reactor_statx(d->reactor, owner, d->file_source, "", AT_EMPTY_PATH, STATX_TYPE,
                             &d->metadata, d, &d->io);
        if (!r)
            d->stage = WAIT_STAT;
    } else if (d->stage == PATH_READY) {
        if (!(d->metadata.stx_mask & STATX_TYPE))
            return -EOPNOTSUPP;
        if (!S_ISSOCK(d->metadata.stx_mode))
            return -ENOTSOCK;
        r = gb_reactor_source_take(d->reactor, owner, d->file_source, &d->path_fd);
        if (r)
            return r;
        d->file_source = 0;
        d->target.kind = GB_DIAL_PEER;
        r = peer_path(&d->target.peer, d->path_fd);
        if (!r)
            d->stage = DIALING;
    }
    return r;
}
static int release_sources(struct gb_dial *d)
{
    int first = 0;
    gb_source *sources[] = {&d->base, &d->file_source};
    for (unsigned i = 0; i < 2; ++i)
        if (*sources[i]) {
            int r = gb_reactor_source_release(d->reactor, d->options.stream.owner, *sources[i]);
            *sources[i] = 0;
            if (!first)
                first = r;
        }
    return first;
}
int gb_dial_progress(struct gb_dial *d, size_t budget)
{
    int r = owned(d);
    if (r)
        return r;
    uint64_t now;
    r = gb_sys_monotonic(&now);
    if (r)
        return r;
    if (budget > d->last_limit)
        d->pressure = false;
    d->last_limit = budget;
    if (d->retry_at && now >= d->retry_at)
        d->retry_at = 0;
    if (!d->ready && !d->taken && !d->stopping && now >= d->options.stream.deadline_ns) {
        r = gb_dial_stop(d, -ETIMEDOUT);
        if (r)
            return r;
    }
    for (unsigned step = 0; step < 64; ++step) {
        if (!d->stopping && d->winner && !d->ready && !d->retry_at)
            r = prepare_winner(d, budget);
        else if (d->cancel_cursor) {
            struct attempt *a = d->cancel_cursor;
            d->cancel_cursor = a->next;
            if (a == d->winner && !d->stopping)
                continue;
            if (a->held_connect) {
                r = gb_stream_ack(a->stream, GB_STREAM_CONNECT,
                                  d->options.stream.connect_operation);
                if (r)
                    return r;
                a->held_connect = false;
                d->winner = nullptr;
            }
            r = gb_stream_stop(a->stream, d->failure ? d->failure : -ECANCELED);
            queue(a);
        } else if (d->ready_head || (d->retry_first && d->retry_first->retry_at <= now)) {
            struct attempt *a = d->ready_head;
            if (d->retry_first && d->retry_first->retry_at <= now && (!a || !d->ready_turn))
                a = d->retry_first;
            d->ready_turn = a->place == RETRY;
            r = attempt_step(a, now);
        } else if (d->retry_at)
            break;
        else if (d->resolver && (d->helper_changed || d->stopping)) {
            r = helper_step(d);
            if (r)
                d->helper_changed = true;
            if (!r && d->stopping) {
                /* A stopped helper sleeps on its kernel operations. */
                d->helper_changed = false;
                break;
            }
        } else if (d->stopping) {
            if (d->io && !d->cancel && !d->cancel_sent) {
                r = gb_reactor_cancel(d->reactor, d->options.stream.owner, d->io, d, &d->cancel);
                if (!r)
                    d->cancel_sent = true;
            } else
                break;
        } else if (d->stage == START_LOOKUP) {
            uint64_t epoch;
            r = gb_epoch_reserve(d->options.epochs, 1, &epoch);
            if (r) {
                int stopped = gb_dial_stop(d, r);
                if (stopped)
                    return stopped;
                r = 0;
                continue;
            }
            r = gb_resolver_start(&d->resolver, d->reactor, epoch, d->options.resolver,
                                  &d->options.lookup, d->options.stream.deadline_ns);
            if (d->resolver) {
                d->stage = LOOKUP;
                int observed = gb_resolver_observe(d->resolver, helper_changed, d);
                if (observed)
                    return observed;
            }
        } else if (d->stage == OPEN_PATH || d->stage == STAT_PATH || d->stage == PATH_READY)
            r = d->file_error ? gb_dial_stop(d, d->file_error) : path_step(d);
        else if (d->stage == DIALING && !d->all_issued && !d->pressure && now >= d->next_start)
            r = start_attempt(d, budget, now);
        else
            break;
        if (r) {
            if (transient(r))
                retry(d, now, r);
            else {
                int stopped = gb_dial_stop(d, r);
                if (stopped)
                    return stopped;
            }
            r = 0;
        }
    }
    if (!d->stopping && !d->winner && !d->taken && d->stage == DIALING && d->all_issued &&
        !d->active) {
        r = gb_dial_stop(d, d->first_error ? d->first_error : -EHOSTUNREACH);
        if (r)
            return r;
    }
    if (d->stopping || d->stage == DIALING || d->taken) {
        r = release_sources(d);
        if (r && !d->failure)
            d->failure = r;
    }
    if (d->stopping && !d->active && !d->resolver && !d->io && !d->cancel) {
        if (d->path_fd >= 0) {
            (void)close(d->path_fd);
            d->path_fd = -1;
        }
        d->resolving = false;
        if (!d->taken && !d->ready) {
            d->result = (struct gb_dial_result){
                .connected = {.generation = d->options.stream.generation,
                              .operation = d->options.stream.connect_operation,
                              .observed_ns = now,
                              .status = d->failure,
                              .direction = GB_STREAM_CONNECT},
                .peer = {.path_fd = -1}};
            d->ready = true;
        }
        d->stage = FINISH;
    }
    return 0;
}
int gb_dial_next(struct gb_dial *d, struct gb_dial_result *out)
{
    int r = owned(d);
    if (r || !out)
        return r ? r : -EINVAL;
    if (!d->ready || d->taken)
        return 0;
    if (d->winner) {
        struct attempt *a = d->winner;
        r = gb_stream_observe(a->stream, nullptr, nullptr);
        if (r)
            return r;
        d->result.stream = a->stream;
        d->winner = nullptr;
        unlink_attempt(a);
        d->path_fd = -1;
    }
    *out = d->result;
    d->result = (struct gb_dial_result){.peer = {.path_fd = -1}};
    d->taken = true;
    d->ready = false;
    changed(d);
    return 1;
}
int gb_dial_status(const struct gb_dial *d, struct gb_dial_status *status)
{
    int r = owned(d);
    if (r || !status)
        return r ? r : -EINVAL;
    *status = (struct gb_dial_status){.wake_at = UINT64_MAX,
                                      .ready = d->ready,
                                      .closed = d->taken && !d->active && !d->resolver && !d->io &&
                                                !d->cancel && !d->base && !d->file_source,
                                      .retry_error = d->retry_error};
    r = allocation(d, &status->allocation, &status->reserved);
    if (r)
        return r;
    if (status->closed)
        return 0;
    uint64_t wake = UINT64_MAX;
    if (!d->ready && !d->taken && !d->stopping)
        wake = d->options.stream.deadline_ns;
    if (d->retry_first && d->retry_first->retry_at < wake)
        wake = d->retry_first->retry_at;
    if (d->retry_at && d->retry_at < wake)
        wake = d->retry_at;
    if (d->ready || d->ready_head || d->cancel_cursor || (d->helper_changed && !d->retry_at))
        wake = 0;
    if (!d->retry_at) {
        if (!d->stopping &&
            (d->stage == START_LOOKUP || d->stage == OPEN_PATH || d->stage == STAT_PATH ||
             d->stage == PATH_READY || (d->winner && !d->ready)))
            wake = 0;
        if (!d->stopping && d->stage == DIALING && !d->all_issued && !d->pressure &&
            d->next_start < wake)
            wake = d->next_start;
        if (d->stopping &&
            ((d->io && !d->cancel && !d->cancel_sent) ||
             (!d->active && !d->resolver && !d->io && !d->cancel && !d->ready && !d->taken)))
            wake = 0;
    }
    status->wake_at = wake;
    return 0;
}
int gb_dial_destroy(struct gb_dial **handle)
{
    if (!handle)
        return -EINVAL;
    if (!*handle)
        return 0;
    struct gb_dial *d = *handle;
    struct gb_dial_status status;
    int r = gb_dial_status(d, &status);
    if (r)
        return r;
    if (!status.closed || d->path_fd >= 0 || d->addresses.storage.bytes ||
        d->owned_bytes != sizeof(*d))
        return -EBUSY;
    free_sized(d, sizeof(*d));
    *handle = nullptr;
    return 0;
}

void gb_dial__attempt_changed(void *context)
{
    attempt_changed(context);
}

int gb_dial__attempt_step(struct gb_dial_attempt *a, uint64_t now)
{
    return attempt_step(a, now);
}

void gb_dial__unqueue(struct gb_dial_attempt *a)
{
    unqueue(a);
}

int gb_dial__path_event(void *context, const struct gb_io_event *event)
{
    return path_event(context, event);
}
