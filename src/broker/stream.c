#include "reactor/syscalls.h"
#include "stream_internal.h"
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

static constexpr enum gb_stream_stage CREATING = GB_STREAM_STAGE_CREATING;
static constexpr enum gb_stream_stage CONNECTING = GB_STREAM_STAGE_CONNECTING;
static constexpr enum gb_stream_stage CONNECTED = GB_STREAM_STAGE_CONNECTED;
static constexpr enum gb_stream_stage OPEN = GB_STREAM_STAGE_OPEN;
static constexpr enum gb_stream_stage CLOSED = GB_STREAM_STAGE_CLOSED;
static constexpr enum gb_stream_phase IDLE = GB_STREAM_PHASE_IDLE;
static constexpr enum gb_stream_phase WORKING = GB_STREAM_PHASE_WORKING;
static constexpr enum gb_stream_phase WAITING = GB_STREAM_PHASE_WAITING;
static constexpr enum gb_stream_phase READY = GB_STREAM_PHASE_READY;
static constexpr enum gb_stream_phase DELIVERED = GB_STREAM_PHASE_DELIVERED;
static constexpr enum gb_stream_phase FILLING = GB_STREAM_PHASE_FILLING;
enum { DIRECTIONS = GB_STREAM_DIRECTIONS, NO_DIRECTION = GB_STREAM_NO_DIRECTION };
#define lane gb_stream_lane
static thread_local uint8_t cookie;
static int owned(const struct gb_stream *s)
{
    return !s ? -EINVAL : s->thread != &cookie ? -EXDEV : s->notifying ? -EBUSY : 0;
}
static void changed(struct gb_stream *s)
{
    if (s->notify) {
        s->notifying = true;
        s->notify(s->notify_owner);
        s->notifying = false;
    }
}
int gb_stream_observe(struct gb_stream *s, void (*notify)(void *), void *owner)
{
    int r = owned(s);
    if (r)
        return r;
    s->notify = notify;
    s->notify_owner = owner;
    changed(s);
    return 0;
}
static int clock_result(struct lane *lane)
{
    return gb_sys_monotonic(&lane->observed);
}
static int configure_socket(struct gb_stream *s, int fd)
{
    int receive = (int)s->options.socket_receive_bytes, send = (int)s->options.socket_send_bytes;
    int yes = 1;
    if ((receive && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof(receive)) < 0) ||
        (send && setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send, sizeof(send)) < 0) ||
        (s->options.no_delay && setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) < 0))
        return -errno;
    return 0;
}
static void publish(struct gb_stream *s, unsigned direction)
{
    struct lane *lane = &s->lanes[direction];
    if (lane->phase != WAITING || lane->target || lane->cancel)
        return;
    if (direction == GB_STREAM_CONNECT && (s->deadline || s->deadline_cancel))
        return;
    lane->phase = READY;
    lane->next = NO_DIRECTION;
    if (s->ready_tail != NO_DIRECTION)
        s->lanes[s->ready_tail].next = (uint8_t)direction;
    else
        s->ready_head = (uint8_t)direction;
    s->ready_tail = (uint8_t)direction;
    changed(s);
}
int gb_stream_stop(struct gb_stream *s, int reason)
{
    int r = owned(s);
    if (r || reason >= 0 || reason < -4095)
        return r ? r : -EINVAL;
    if (s->stopping)
        return 0;
    s->stopping = true;
    s->failure = reason;
    for (unsigned i = 0; i < DIRECTIONS; ++i)
        if (s->lanes[i].phase == WORKING || s->lanes[i].phase == FILLING)
            s->lanes[i].cancel_requested = true;
    changed(s);
    return 0;
}
static int accept_event(void *context, const struct gb_io_event *event)
{
    struct gb_stream *s = context;
    int r = owned(s);
    if (r || event->context != s || event->owner != s->options.owner ||
        (event->flags & ~(uint32_t)IORING_CQE_F_SOCK_NONEMPTY))
        return r ? r : -EPROTO;
    if (event->ticket == s->deadline_cancel) {
        if (event->flags)
            return -EPROTO;
        s->deadline_cancel = 0;
    } else if (event->ticket == s->deadline) {
        if (event->flags)
            return -EPROTO;
        s->deadline = 0;
        if (s->stage < CONNECTED && !s->stopping && event->result != -ECANCELED) {
            r = gb_stream_stop(s, event->result < 0 ? event->result : -ETIMEDOUT);
            if (r)
                return r;
        }
    } else {
        unsigned direction = 0;
        while (direction < DIRECTIONS && event->ticket != s->lanes[direction].target &&
               event->ticket != s->lanes[direction].cancel)
            ++direction;
        if (direction == DIRECTIONS)
            return -ESTALE;
        struct lane *lane = &s->lanes[direction];
        if (event->ticket == lane->cancel) {
            if (event->flags)
                return -EPROTO;
            lane->cancel = 0;
        } else {
            if (event->flags && direction != GB_STREAM_READ)
                return -EPROTO;
            lane->target = 0;
            int clock_error = clock_result(lane);
            if (clock_error) {
                lane->observed = 0;
                lane->result = clock_error;
                r = gb_stream_stop(s, clock_error);
                if (r)
                    return r;
            }
            if (direction == GB_STREAM_CONNECT) {
                int result = s->stopping ? s->failure : event->result;
                if (result >= 0 && lane->observed >= s->options.deadline_ns) {
                    result = -ETIMEDOUT;
                    r = gb_stream_stop(s, result);
                    if (r)
                        return r;
                }
                if (s->stage == CREATING && result >= 0) {
                    int fd;
                    r = gb_reactor_take_descriptor(s->reactor, s->options.owner, event->ticket,
                                                   &fd);
                    result = r;
                    if (!result) {
                        result = configure_socket(s, fd);
                        if (!result)
                            result = gb_reactor_source_adopt(s->reactor, s->options.owner, fd,
                                                             &s->source);
                        if (result)
                            (void)close(fd);
                        else
                            s->stage = CONNECTING;
                    }
                } else if (result >= 0)
                    s->stage = CONNECTED;
                if (result < 0) {
                    lane->phase = WAITING;
                    lane->result = result;
                    r = gb_stream_stop(s, result);
                } else if (s->stage == CONNECTED) {
                    lane->phase = WAITING;
                    lane->result = 0;
                }
            } else if (event->result >= 0) {
                uint32_t count = (uint32_t)event->result;
                if (count > lane->length - lane->transferred)
                    return -EPROTO;
                lane->transferred += count;
                if (direction == GB_STREAM_READ) {
                    lane->eof = !count;
                    s->read_eof |= lane->eof;
                    lane->phase = WAITING;
                    lane->result = clock_error;
                } else if (lane->transferred == lane->length)
                    lane->phase = WAITING;
                else if (!count) {
                    lane->phase = WAITING;
                    lane->result = -EIO;
                    r = gb_stream_stop(s, -EIO);
                }
            } else {
                lane->phase = WAITING;
                lane->result = event->result;
                if (event->result != -ECANCELED)
                    r = gb_stream_stop(s, event->result);
            }
            if (r)
                return r;
        }
    }
    r = gb_reactor_retire(s->reactor, s->options.owner, event->ticket);
    changed(s);
    return r;
}
static int cancel_target(struct gb_stream *s, gb_ticket target, gb_ticket *control)
{
    if (!target || *control || s->retry_at)
        return 0;
    int r = gb_reactor_cancel(s->reactor, s->options.owner, target, s, control);
    if (!r)
        return 0;
    s->retry_error = r;
    uint64_t now;
    int clock = gb_sys_monotonic(&now);
    if (clock)
        return clock;
    if (!s->retry_delay)
        s->retry_delay = 1'000'000;
    if (ckd_add(&s->retry_at, now, s->retry_delay))
        s->retry_at = UINT64_MAX - 1;
    return r == -ENOMEM || r == -ENOSPC || r == -EAGAIN || r == -EOVERFLOW ? 0 : r;
}
int gb_stream_progress(struct gb_stream *s)
{
    int r = owned(s);
    if (r)
        return r;
    if (s->retry_at) {
        uint64_t now;
        r = gb_sys_monotonic(&now);
        if (r)
            return r;
        if (now >= s->retry_at) {
            s->retry_at = 0;
            if (s->retry_delay < 64'000'000)
                s->retry_delay *= 2;
        }
    }
    if (s->stopping || s->stage >= CONNECTED) {
        r = cancel_target(s, s->deadline, &s->deadline_cancel);
        if (r)
            return r;
    }
    for (unsigned i = 0; i < DIRECTIONS; ++i) {
        struct lane *lane = &s->lanes[i];
        if ((lane->phase == WORKING || lane->phase == FILLING) &&
            (s->stopping || lane->cancel_requested)) {
            if (lane->phase == FILLING)
                lane->transferred = 0;
            r = cancel_target(s, lane->target, &lane->cancel);
            if (r)
                return r;
            if (!lane->target) {
                lane->phase = WAITING;
                lane->result = i == GB_STREAM_CONNECT ? s->failure : -ECANCELED;
                r = clock_result(lane);
                if (r)
                    return r;
            }
        } else if (lane->phase == WORKING && !lane->target && !lane->cancel) {
            if (i == GB_STREAM_CONNECT) {
                if (s->stage != CONNECTING)
                    return -EPROTO;
                r = gb_reactor_connect(s->reactor, s->options.owner, s->source,
                                       (const struct sockaddr *)&s->address, s->address_bytes, s,
                                       &lane->target);
            } else if (i == GB_STREAM_READ)
                r = gb_reactor_io(s->reactor, s->options.owner, s->source, GB_IO_RECV, s->receive,
                                  lane->length, 0, 0, s, &lane->target);
            else if (lane->length)
                r = gb_reactor_io(s->reactor, s->options.owner, s->source, GB_IO_SEND,
                                  s->send + lane->transferred, lane->length - lane->transferred, 0,
                                  0, s, &lane->target);
            else {
                lane->phase = WAITING;
                r = clock_result(lane);
            }
            if (r) {
                lane->phase = WAITING;
                lane->result = r;
                if (i == GB_STREAM_CONNECT) {
                    int failed = gb_stream_stop(s, r);
                    if (failed)
                        return failed;
                }
                r = clock_result(lane);
                if (r)
                    return r;
            }
        }
        publish(s, i);
    }
    if (s->stage == CONNECTED && !s->deadline && !s->deadline_cancel && !s->stopping)
        s->stage = OPEN;
    if (s->stopping) {
        bool outstanding = s->deadline || s->deadline_cancel;
        for (unsigned i = 0; i < DIRECTIONS; ++i)
            outstanding |= s->lanes[i].target || s->lanes[i].cancel ||
                           s->lanes[i].phase == WORKING || s->lanes[i].phase == FILLING;
        if (!outstanding) {
            if (s->source) {
                r = gb_reactor_source_release(s->reactor, s->options.owner, s->source);
                s->source = 0;
            }
            if (s->stage != CLOSED) {
                s->stage = CLOSED;
                changed(s);
            }
        }
    }
    bool cancellation_pending =
        (s->stopping || s->stage >= CONNECTED) && s->deadline && !s->deadline_cancel;
    for (unsigned i = 0; i < DIRECTIONS; ++i)
        cancellation_pending |= (s->stopping || s->lanes[i].cancel_requested) &&
                                s->lanes[i].target && !s->lanes[i].cancel;
    if (!cancellation_pending)
        s->retry_at = s->retry_delay = 0;
    return r;
}
int gb_stream_initial_allocation(const struct gb_stream_options *options, size_t *out)
{
    if (!options || !out || !options->receive_bytes || !options->send_bytes)
        return -EINVAL;
    size_t bytes;
    if (ckd_add(&bytes, sizeof(struct gb_stream),
                options->defer_receive ? 0 : options->receive_bytes))
        return -EOVERFLOW;
    *out = bytes;
    return 0;
}
int gb_stream_start(struct gb_stream **out, struct gb_reactor *reactor,
                    const struct sockaddr *address, uint32_t length,
                    const struct gb_stream_options *options)
{
    if (!out || !reactor || !address || !options || !options->owner || !options->generation ||
        !options->connect_operation || !options->deadline_ns || !options->receive_bytes ||
        !options->send_bytes || options->socket_receive_bytes > INT_MAX ||
        options->socket_send_bytes > INT_MAX || length < sizeof(sa_family_t) ||
        length > sizeof(struct sockaddr_storage))
        return -EINVAL;
    *out = nullptr;
    sa_family_t family;
    memcpy(&family, address, sizeof(family));
    if (options->no_delay && family == AF_UNIX)
        return -EINVAL;
    if ((family == AF_INET && length != sizeof(struct sockaddr_in)) ||
        (family == AF_INET6 && length != sizeof(struct sockaddr_in6)) ||
        (family == AF_UNIX && (length <= offsetof(struct sockaddr_un, sun_path) ||
                               length > sizeof(struct sockaddr_un))) ||
        (family != AF_UNIX && family != AF_INET && family != AF_INET6))
        return -EINVAL;
    size_t bytes;
    int sized = gb_stream_initial_allocation(options, &bytes);
    if (sized)
        return sized;
    /* Only metadata needs initialization. Receive/send payloads are published
     * by exact completed byte counts; eagerly clearing unused quota is wasted. */
    struct gb_stream *s = malloc(bytes);
    if (!s)
        return -ENOMEM;
    *s = (struct gb_stream){.sink = {accept_event},
                            .thread = &cookie,
                            .reactor = reactor,
                            .options = *options,
                            .allocation = bytes,
                            .address_bytes = length,
                            .ready_head = NO_DIRECTION,
                            .ready_tail = NO_DIRECTION};
    memcpy(&s->address, address, length);
    s->receive = options->defer_receive ? nullptr : (uint8_t *)(s + 1);
    struct lane *control = &s->lanes[GB_STREAM_CONNECT];
    *control = (struct lane){.operation = options->connect_operation, .phase = WORKING};
    int r = gb_reactor_socket(reactor, options->owner, family, SOCK_STREAM | SOCK_CLOEXEC, 0, s,
                              &control->target);
    if (r) {
        free(s);
        return r;
    }
    *out = s;
    r = gb_reactor_at(reactor, options->owner, options->deadline_ns, s, &s->deadline);
    if (r) {
        int stopped = gb_stream_stop(s, r);
        if (stopped)
            abort();
    }
    return r;
}
int gb_stream_address(const struct gb_stream *s, struct sockaddr_storage *address, uint32_t *length)
{
    int r = owned(s);
    if (r || !address || !length)
        return r ? r : -EINVAL;
    *address = s->address;
    *length = s->address_bytes;
    return 0;
}
int gb_stream_prepare_receive(struct gb_stream *s, size_t budget)
{
    int r = owned(s);
    if (r)
        return r;
    if (s->stopping)
        return -ESHUTDOWN;
    if (s->receive)
        return 0;
    if (s->allocation > budget || s->options.receive_bytes > budget - s->allocation)
        return -ENOSPC;
    uint8_t *bytes = malloc(s->options.receive_bytes);
    if (!bytes)
        return -ENOMEM;
    s->receive = bytes;
    s->allocation += s->options.receive_bytes;
    return 0;
}
static int begin(struct gb_stream *s, unsigned direction, uint64_t operation)
{
    int r = owned(s);
    if (r)
        return r;
    struct lane *lane = &s->lanes[direction];
    if (!operation || operation <= lane->last_operation)
        return -ESTALE;
    lane->last_operation = operation;
    if (s->stopping)
        return -ESHUTDOWN;
    if (s->stage != OPEN)
        return -ENOTCONN;
    if (lane->phase != IDLE)
        return -EBUSY;
    if (direction == GB_STREAM_READ && s->read_eof)
        return -ENODATA;
    if (direction == GB_STREAM_READ && !s->receive)
        return -ENOBUFS;
    *lane = (struct lane){.phase = WORKING, .last_operation = operation, .operation = operation};
    return 0;
}
int gb_stream_read(struct gb_stream *s, uint64_t operation)
{
    int r = begin(s, GB_STREAM_READ, operation);
    if (!r) {
        s->lanes[GB_STREAM_READ].length = s->options.receive_bytes;
        changed(s);
    }
    return r;
}
int gb_stream_write_prepare(struct gb_stream *s, uint64_t operation, uint32_t length, size_t budget)
{
    int r = owned(s);
    if (r)
        return r;
    if (length > s->options.send_bytes) {
        if (!operation || operation <= s->lanes[GB_STREAM_WRITE].last_operation)
            return -ESTALE;
        s->lanes[GB_STREAM_WRITE].last_operation = operation;
        return -EMSGSIZE;
    }
    r = begin(s, GB_STREAM_WRITE, operation);
    if (!r && (s->allocation > budget || length > budget - (s->allocation - s->send_capacity))) {
        s->lanes[GB_STREAM_WRITE].phase = IDLE;
        return -ENOSPC;
    }
    if (!r && length > s->send_capacity) {
        uint32_t capacity = s->send_capacity ? s->send_capacity : 64;
        while (capacity < length && capacity <= s->options.send_bytes / 2)
            capacity *= 2;
        if (capacity < length || capacity > s->options.send_bytes)
            capacity = length;
        if (capacity > budget - (s->allocation - s->send_capacity))
            capacity = length;
        /* The previous send has been acknowledged. Its private payload is dead;
         * release before allocating, with no copy or overlapping capacity peak. */
        if (s->send)
            free_sized(s->send, s->send_capacity);
        s->allocation -= s->send_capacity;
        s->send_capacity = 0;
        s->send = malloc(capacity);
        if (!s->send && capacity != length) {
            capacity = length;
            s->send = malloc(capacity);
        }
        if (!s->send) {
            s->lanes[GB_STREAM_WRITE].phase = IDLE;
            r = -ENOMEM;
        } else {
            s->send_capacity = capacity;
            s->allocation += capacity;
        }
    }
    if (!r) {
        s->lanes[GB_STREAM_WRITE].length = length;
        s->lanes[GB_STREAM_WRITE].phase = length ? FILLING : WORKING;
        changed(s);
    }
    return r;
}
int gb_stream_write_part(struct gb_stream *s, uint64_t operation, struct gb_bytes bytes)
{
    int r = owned(s);
    if (r || (bytes.length && !bytes.data))
        return r ? r : -EINVAL;
    struct lane *lane = &s->lanes[GB_STREAM_WRITE];
    if (lane->operation != operation)
        return -ESTALE;
    if (s->stopping || lane->cancel_requested || lane->phase != FILLING)
        return -ECANCELED;
    if (bytes.length > lane->length - lane->transferred)
        return -EMSGSIZE;
    if (bytes.length)
        memcpy(s->send + lane->transferred, bytes.data, bytes.length);
    lane->transferred += bytes.length;
    if (lane->transferred == lane->length) {
        lane->transferred = 0;
        lane->phase = WORKING;
        changed(s);
    }
    return 0;
}
int gb_stream_write_quota(struct gb_stream *s, uint64_t operation, struct gb_bytes bytes,
                          size_t budget)
{
    if (bytes.length && !bytes.data)
        return -EINVAL;
    int r = gb_stream_write_prepare(s, operation, bytes.length, budget);
    if (!r && bytes.length) {
        r = gb_stream_write_part(s, operation, bytes);
        if (r)
            abort(); /* Accepted private storage cannot change during this call. */
    }
    return r;
}
int gb_stream_write(struct gb_stream *s, uint64_t operation, struct gb_bytes bytes)
{
    return gb_stream_write_quota(s, operation, bytes, SIZE_MAX);
}
int gb_stream_cancel(struct gb_stream *s, enum gb_stream_direction direction, uint64_t operation)
{
    int r = owned(s);
    if (r || (unsigned)direction >= DIRECTIONS)
        return r ? r : -EINVAL;
    struct lane *lane = &s->lanes[direction];
    if (lane->operation != operation || lane->phase == IDLE)
        return -ESTALE;
    if (lane->phase != WORKING && lane->phase != FILLING)
        return -EALREADY;
    if (direction == GB_STREAM_CONNECT)
        return gb_stream_stop(s, -ECANCELED);
    if (!lane->cancel_requested) {
        lane->cancel_requested = true;
        changed(s);
    }
    return 0;
}
int gb_stream_next(struct gb_stream *s, struct gb_stream_result *out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    if (s->ready_head == NO_DIRECTION)
        return 0;
    uint8_t direction = s->ready_head;
    struct lane *lane = &s->lanes[direction];
    s->ready_head = lane->next;
    if (s->ready_head == NO_DIRECTION)
        s->ready_tail = NO_DIRECTION;
    lane->phase = DELIVERED;
    *out = (struct gb_stream_result){.generation = s->options.generation,
                                     .operation = lane->operation,
                                     .observed_ns = lane->observed,
                                     .direction = direction,
                                     .status = lane->result,
                                     .transferred = lane->transferred,
                                     .eof = lane->eof};
    if (direction == GB_STREAM_READ)
        out->bytes = (struct gb_bytes){s->receive, lane->transferred};
    return 1;
}
int gb_stream_ack(struct gb_stream *s, enum gb_stream_direction direction, uint64_t operation)
{
    int r = owned(s);
    if (r || (unsigned)direction >= DIRECTIONS)
        return r ? r : -EINVAL;
    struct lane *lane = &s->lanes[direction];
    if (lane->phase != DELIVERED || lane->operation != operation)
        return -ESTALE;
    lane->phase = IDLE;
    return 0;
}
int gb_stream_status(const struct gb_stream *s, struct gb_stream_status *out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    bool runnable = s->ready_head != NO_DIRECTION;
    for (unsigned i = 0; i < DIRECTIONS; ++i) {
        const struct lane *lane = &s->lanes[i];
        runnable |=
            (lane->phase == WORKING || lane->phase == WAITING) && !lane->target && !lane->cancel;
        runnable |= lane->phase == FILLING && (s->stopping || lane->cancel_requested);
    }
    /* CONNECT completion may only be waiting for deadline cancellation. */
    if (s->lanes[0].phase == WAITING && (s->deadline || s->deadline_cancel))
        runnable = s->ready_head != NO_DIRECTION;
    *out = (struct gb_stream_status){.generation = s->options.generation,
                                     .retry_at = s->retry_at,
                                     .allocation = s->allocation,
                                     .failure = s->failure,
                                     .retry_error = s->retry_error,
                                     .connected = s->stage == OPEN && !s->stopping,
                                     .stopping = s->stopping,
                                     .closed = s->stage == CLOSED,
                                     .runnable = runnable};
    return 0;
}
int gb_stream_destroy(struct gb_stream **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_stream *s = *handle;
    int r = owned(s);
    if (r)
        return r;
    if (s->stage != CLOSED)
        return -EBUSY;
    for (unsigned i = 0; i < DIRECTIONS; ++i)
        if (s->lanes[i].phase != IDLE)
            return -EBUSY;
    if (s->send)
        free_sized(s->send, s->send_capacity);
    size_t separate_receive = s->options.defer_receive && s->receive ? s->options.receive_bytes : 0;
    if (separate_receive)
        free_sized(s->receive, separate_receive);
    free_sized(s, s->allocation - s->send_capacity - separate_receive);
    *handle = nullptr;
    return 0;
}
