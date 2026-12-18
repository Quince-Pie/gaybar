#include "connection.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>

static thread_local unsigned char owner_cookie;
enum { READABLE, WRITABLE, WATCHES };
struct watch {
    gb_ticket ticket, cancel;
};
struct gb_wayland {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    struct wl_display *display;
    const void *thread;
    uint64_t owner;
    gb_source source;
    struct watch watches[WATCHES];
    struct gb_wayland_error error;
    struct gb_wayland_stats stats;
    uint32_t output_limit;
    bool readable, writable, blocked, driving;
};

static int owned(const struct gb_wayland *c)
{
    return !c ? -EINVAL : c->thread == &owner_cookie ? 0 : -EXDEV;
}
static int fail(struct gb_wayland *c, int error)
{
    if (!c->error.error) {
        c->error.error = error;
        if (wl_display_get_error(c->display) == EPROTO) {
            const struct wl_interface *interface = nullptr;
            c->error.protocol_code =
                wl_display_get_protocol_error(c->display, &interface, &c->error.object_id);
            c->error.interface = interface ? interface->name : nullptr;
            c->error.error = -EPROTO;
        }
    }
    return c->error.error;
}
static void cancel_read(struct gb_wayland *c)
{
    if (!c->stats.reading)
        return;
    c->stats.reading = false;
    ++c->stats.cancelled;
    wl_display_cancel_read(c->display);
}
static int read_events(struct gb_wayland *c)
{
    c->stats.reading = false;
    c->readable = false;
    ++c->stats.read;
    /* libwayland consumes the prepare even on read failure. A second cancel
     * would corrupt its reader count, so clear our state before calling it. */
    return wl_display_read_events(c->display) < 0 ? fail(c, -errno) : 0;
}
static int accept_event(void *context, const struct gb_io_event *event)
{
    struct gb_wayland *c = context;
    int result = owned(c);
    if (result < 0)
        return result;
    if (event->context != c || event->owner != c->owner || event->flags)
        return -EPROTO;
    for (unsigned i = 0; i < WATCHES; ++i) {
        struct watch *watch = &c->watches[i];
        bool target = event->ticket == watch->ticket, control = event->ticket == watch->cancel;
        if (!target && !control)
            continue;
        result = gb_reactor_retire(c->reactor, c->owner, event->ticket);
        if (result < 0)
            return result;
        if (control) {
            watch->cancel = 0;
            return 0;
        }
        watch->ticket = 0;
        if (c->stats.stopping)
            return 0;
        if (event->result < 0) {
            (void)fail(c, event->result);
            return 0;
        }
        uint32_t allowed = (i == READABLE ? POLLIN : POLLOUT) | POLLERR | POLLHUP | POLLNVAL;
        if (!(event->result & (int32_t)allowed)) {
            (void)fail(c, -EPROTO);
            return 0;
        }
        if (event->result & POLLNVAL) {
            (void)fail(c, -EBADF);
            return 0;
        }
        if (i == READABLE)
            c->readable = true;
        else
            c->writable = true;
        return 0;
    }
    return -ESTALE;
}
int gb_wayland_attach(struct gb_wayland **out, struct gb_reactor *reactor, uint64_t owner,
                      struct wl_display *display, uint32_t io_bytes)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !owner || !display || io_bytes < 65536 || io_bytes > (1u << 30) ||
        (io_bytes & (io_bytes - 1)))
        return -EINVAL;
    struct gb_wayland *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    *c = (struct gb_wayland){.sink = {accept_event},
                             .reactor = reactor,
                             .display = display,
                             .thread = &owner_cookie,
                             .owner = owner};
    int result =
        gb_reactor_source_duplicate(reactor, owner, wl_display_get_fd(display), &c->source);
    if (result < 0) {
        free(c);
        return result;
    }
    wl_display_set_max_buffer_size(display, io_bytes);
    c->output_limit = c->stats.output_credit = io_bytes;
    *out = c;
    return 0;
}
struct wl_display *gb_wayland_display(struct gb_wayland *c)
{
    return owned(c) < 0 ? nullptr : c->display;
}
int gb_wayland_reserve_output(struct gb_wayland *c, uint32_t bytes)
{
    int result = owned(c);
    if (result < 0)
        return result;
    if (c->stats.stopping)
        return -ESHUTDOWN;
    if (c->error.error)
        return c->error.error;
    if (c->stats.reading)
        return -EBUSY;
    if (bytes > c->output_limit)
        return -EMSGSIZE;
    if (bytes > c->stats.output_credit)
        return -EAGAIN;
    c->stats.output_credit -= bytes;
    return 0;
}
static int arm(struct gb_wayland *c, unsigned index)
{
    struct watch *watch = &c->watches[index];
    if (watch->ticket || watch->cancel)
        return 0;
    int result = gb_reactor_watch(c->reactor, c->owner, c->source,
                                  index == READABLE ? POLLIN : POLLOUT, false, c, &watch->ticket);
    if (!result && index == WRITABLE)
        ++c->stats.write_waits;
    return result;
}
static int flush(struct gb_wayland *c)
{
    if (!c->blocked || c->writable) {
        c->writable = false;
        ++c->stats.flushes;
        int result = wl_display_flush(c->display);
        if (result >= 0) {
            c->blocked = false;
            c->stats.output_credit = c->output_limit;
        } else if (errno == EAGAIN)
            c->blocked = true;
        /* Read the peer's pending protocol error after a failed send. */
        else if (errno == EPIPE)
            c->blocked = false;
        else
            return fail(c, -errno);
    }
    return c->blocked ? arm(c, WRITABLE) : 0;
}
static int can_drive(struct gb_wayland *c)
{
    int result = owned(c);
    if (result < 0)
        return result;
    if (c->driving || c->stats.reading)
        return -EBUSY;
    if (c->stats.stopping)
        return -ESHUTDOWN;
    return c->error.error;
}
int gb_wayland_dispatch_pending(struct gb_wayland *c, uint32_t budget)
{
    int result = can_drive(c);
    if (result < 0)
        return result;
    if (!budget)
        return -EINVAL;
    c->driving = true;
    for (uint32_t i = 0; i < budget; ++i) {
        result = wl_display_dispatch_pending_single(c->display);
        if (result <= 0) {
            if (result < 0)
                result = fail(c, -errno);
            break;
        }
        ++c->stats.dispatched;
        if (c->stats.stopping) {
            result = -ESHUTDOWN;
            break;
        }
    }
    c->driving = false;
    return result < 0 ? result : 0;
}
int gb_wayland_prepare(struct gb_wayland *c)
{
    int result = can_drive(c);
    if (result < 0)
        return result;
    result = flush(c);
    if (result < 0)
        return result;
    if (wl_display_prepare_read(c->display) < 0)
        return errno == EAGAIN ? 1 : fail(c, -errno);
    c->stats.reading = true;
    ++c->stats.prepared;
    if (c->readable) {
        result = read_events(c);
        return result < 0 ? result : 1;
    }
    result = arm(c, READABLE);
    if (result < 0)
        cancel_read(c);
    return result;
}
int gb_wayland_begin(struct gb_wayland *c, uint32_t budget)
{
    int result = gb_wayland_dispatch_pending(c, budget);
    return result < 0 ? result : gb_wayland_prepare(c);
}
int gb_wayland_finish(struct gb_wayland *c)
{
    int result = owned(c);
    if (result < 0)
        return result;
    if (c->driving)
        return -EBUSY;
    if (c->stats.reading) {
        if (c->readable && !c->stats.stopping && !c->error.error)
            return read_events(c);
        cancel_read(c);
    }
    return c->error.error;
}
int gb_wayland_stop(struct gb_wayland *c)
{
    int result = owned(c);
    if (result < 0)
        return result;
    c->stats.stopping = true;
    cancel_read(c);
    int error = 0;
    for (unsigned i = 0; i < WATCHES; ++i) {
        struct watch *watch = &c->watches[i];
        if (!watch->ticket || watch->cancel)
            continue;
        result = gb_reactor_cancel(c->reactor, c->owner, watch->ticket, c, &watch->cancel);
        if (result < 0 && !error)
            error = result;
    }
    return error;
}
int gb_wayland_get_error(const struct gb_wayland *c, struct gb_wayland_error *error)
{
    int result = owned(c);
    if (result < 0 || !error)
        return result < 0 ? result : -EINVAL;
    *error = c->error;
    return 0;
}
int gb_wayland_get_stats(const struct gb_wayland *c, struct gb_wayland_stats *stats)
{
    int result = owned(c);
    if (result < 0 || !stats)
        return result < 0 ? result : -EINVAL;
    *stats = c->stats;
    stats->write_blocked = c->blocked;
    return 0;
}
int gb_wayland_destroy(struct gb_wayland **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_wayland *c = *handle;
    if (!c)
        return 0;
    int result = owned(c);
    if (result < 0)
        return result;
    if (!c->stats.stopping || c->stats.reading || c->driving)
        return -EBUSY;
    for (unsigned i = 0; i < WATCHES; ++i)
        if (c->watches[i].ticket || c->watches[i].cancel)
            return -EBUSY;
    result = gb_reactor_source_release(c->reactor, c->owner, c->source);
    wl_display_disconnect(c->display);
    free(c);
    *handle = nullptr;
    return result;
}
