#include "seat.h"
#include "reactor/syscalls.h"
#include "worker/supervisor.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct queued_key {
    union {
        struct gb_key_input input;
        struct {
            uint8_t *data;
            uint32_t bytes;
        } commit;
    };
    struct gb_key_event event;
    uint64_t map;
};
struct gb_key_device {
    struct gb_keyboards *keys;
    struct gb_key_device *ready_next, *timer_next, **timer_link;
    struct gb_worker *worker;
    gb_key_refresh refresh;
    void *refresh_owner;
    struct queued_key *queue, held;
    size_t first, count, capacity;
    size_t worker_bytes;
    uint64_t worker_address, worker_policy;
    uint32_t worker_batch;
    struct gb_key_input state;
    uint64_t seat, surface, focus_floor, map, installed, rejected, sent_map, sequence;
    uint64_t next_repeat;
    uint32_t extent, remaining, rate, delay;
    int fd;
    enum gb_key_command command;
    bool queued, ready, more, repeating, removed, aborting, retiring, gap;
};
struct gb_keyboards {
    struct gb_reactor *reactor;
    struct gb_epoch_allocator *epochs;
    char *executable;
    struct gb_keyboard_limits limits;
    struct gb_key_device *head, *tail, *timers;
    size_t used, worker_bytes, devices, workers, worker_storage;
    uint64_t address_reserved, space_revision, worker_policy;
    gb_key_delivery deliver;
    void *owner;
};
static void notify(void *owner)
{
    struct gb_key_device *d = owner;
    if (d->queued)
        return;
    struct gb_keyboards *k = d->keys;
    d->queued = true;
    d->ready_next = nullptr;
    if (k->tail)
        k->tail->ready_next = d;
    else
        k->head = d;
    k->tail = d;
}
static int worker_charge(const struct gb_keyboard_limits *limits, size_t *bytes)
{
    int r = gb_worker_resolver_storage(limits->output_bytes, bytes);
    return r                                                                           ? r
           : ckd_add(bytes, *bytes, GB_KEY_HEADER + limits->batch_keys * GB_KEY_INPUT) ? -EOVERFLOW
                                                                                       : 0;
}
int gb_keyboards_prepare_limits(const struct gb_keyboards *k,
                                const struct gb_keyboard_limits *limits,
                                struct gb_keyboard_change *change)
{
    if (!change || !gb_keyboard_limits_valid(limits))
        return -EINVAL;
    struct gb_keyboard_change result = {.limits = *limits};
    int r = worker_charge(limits, &result.worker_bytes);
    if (r)
        return r;
    if (k) {
        result.new_worker_policy = k->limits.address_bytes != limits->address_bytes ||
                                   k->limits.batch_keys != limits->batch_keys ||
                                   k->limits.output_bytes != limits->output_bytes;
        result.changed = result.new_worker_policy ||
                         k->limits.metadata_bytes != limits->metadata_bytes ||
                         k->limits.total_address_bytes != limits->total_address_bytes ||
                         k->limits.timeout_ns != limits->timeout_ns;
        if (!result.changed) {
            *change = result;
            return 0;
        }
        if ((result.new_worker_policy && k->worker_policy == UINT64_MAX) ||
            k->space_revision == UINT64_MAX)
            return -EOVERFLOW;
        size_t base = k->used - k->worker_storage;
        if (k->used > limits->metadata_bytes || k->address_reserved > limits->total_address_bytes ||
            (k->workers && (result.worker_bytes > (limits->metadata_bytes - base) / k->workers ||
                            limits->address_bytes > limits->total_address_bytes / k->workers)))
            return -ENOSPC;
    }
    *change = result;
    return 0;
}
void gb_keyboards_commit_limits(struct gb_keyboards *k, const struct gb_keyboard_change *change)
{
    if (k && change->changed) {
        k->worker_policy += change->new_worker_policy;
        k->limits = change->limits;
        k->worker_bytes = change->worker_bytes;
        ++k->space_revision;
    }
}
static void untime(struct gb_key_device *d)
{
    if (!d->timer_link)
        return;
    *d->timer_link = d->timer_next;
    if (d->timer_next)
        d->timer_next->timer_link = d->timer_link;
    d->timer_link = nullptr;
}
static void schedule(struct gb_key_device *d)
{
    untime(d);
    if (!d->repeating || !d->rate || d->count || d->removed || !d->next_repeat)
        return;
    struct gb_key_device **link = &d->keys->timers;
    while (*link && (*link)->next_repeat <= d->next_repeat)
        link = &(*link)->timer_next;
    d->timer_next = *link;
    if (*link)
        (*link)->timer_link = &d->timer_next;
    *link = d;
    d->timer_link = link;
}
static void release_key(struct queued_key *q)
{
    if (q->event.snapshot.owner)
        q->event.snapshot.release(q->event.snapshot.owner);
}
static void cancel_repeat(struct gb_key_device *d)
{
    untime(d);
    if (d->repeating)
        release_key(&d->held);
    d->repeating = false;
    d->next_repeat = 0;
}
static void pop(struct gb_key_device *d)
{
    if (d->queue[d->first].event.text_commit) {
        d->keys->used -= d->queue[d->first].commit.bytes;
        free(d->queue[d->first].commit.data);
    }
    release_key(&d->queue[d->first]);
    d->first = (d->first + 1) % d->capacity;
    --d->count;
}
static int push(struct gb_key_device *d, const struct queued_key *q)
{
    struct gb_keyboards *k = d->keys;
    if (d->count == d->capacity) {
        size_t available = (k->limits.metadata_bytes - k->used) / sizeof(*d->queue);
        size_t add = d->capacity ? d->capacity : 8;
        if (add > available)
            add = available;
        if (!add)
            return -ENOSPC;
        size_t cap = d->capacity + add;
        struct queued_key *entries = malloc(cap * sizeof(*entries));
        if (!entries)
            return -ENOMEM;
        size_t tail = d->capacity - d->first;
        if (d->count) {
            memcpy(entries, d->queue + d->first, tail * sizeof(*entries));
            memcpy(entries + tail, d->queue, d->first * sizeof(*entries));
        }
        free(d->queue);
        d->queue = entries;
        d->first = 0;
        d->capacity = cap;
        k->used += add * sizeof(*entries);
    }
    d->queue[(d->first + d->count++) % d->capacity] = *q;
    q->event.snapshot.acquire(q->event.snapshot.owner);
    untime(d);
    notify(d);
    return 0;
}
int gb_keyboards_create(struct gb_keyboards **out, struct gb_reactor *reactor,
                        struct gb_epoch_allocator *epochs, const char *executable,
                        const struct gb_keyboard_limits *limits, gb_key_delivery deliver,
                        void *owner)
{
    if (!out || !reactor || !epochs || !executable || !deliver || !gb_keyboard_limits_valid(limits))
        return -EINVAL;
    *out = nullptr;
    size_t size = sizeof(struct gb_keyboards) + strlen(executable) + 1, worker;
    int r = worker_charge(limits, &worker);
    if (r)
        return r;
    if (size > limits->metadata_bytes)
        return -ENOSPC;
    struct gb_keyboards *k = calloc(1, size);
    if (!k)
        return -ENOMEM;
    *k = (struct gb_keyboards){.reactor = reactor,
                               .epochs = epochs,
                               .executable = (char *)(k + 1),
                               .limits = *limits,
                               .used = size,
                               .worker_bytes = worker,
                               .deliver = deliver,
                               .owner = owner,
                               .space_revision = 1};
    strcpy(k->executable, executable);
    *out = k;
    return 0;
}
int gb_key_device_create(struct gb_keyboards *k, uint64_t seat, gb_key_refresh refresh, void *owner,
                         struct gb_key_device **out)
{
    if (!k || !seat || !out || !refresh)
        return -EINVAL;
    *out = nullptr;
    if (sizeof(struct gb_key_device) > k->limits.metadata_bytes - k->used)
        return -ENOSPC;
    struct gb_key_device *d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    *d = (struct gb_key_device){
        .keys = k, .seat = seat, .fd = -1, .refresh = refresh, .refresh_owner = owner};
    k->used += sizeof(*d);
    ++k->devices;
    *out = d;
    return 0;
}
void gb_key_device_focus(struct gb_key_device *d, uint64_t surface)
{
    if (!d)
        return;
    if (d->worker_policy != d->keys->worker_policy) {
        d->retiring = d->worker != nullptr;
        d->rejected = 0;
    }
    cancel_repeat(d);
    d->state = (struct gb_key_input){};
    d->surface = surface;
    if (surface && gb_epoch_reserve(d->keys->epochs, 1, &d->state.focus))
        d->surface = 0;
    d->focus_floor = d->state.focus;
    d->gap = false;
    notify(d);
}
void gb_key_device_map(struct gb_key_device *d, int fd, uint32_t extent)
{
    if (!d) {
        if (fd >= 0)
            close(fd);
        return;
    }
    cancel_repeat(d);
    if (d->fd >= 0)
        close(d->fd);
    d->fd = fd;
    d->extent = extent;
    d->map = 0;
    if (fd >= 0 && extent && gb_epoch_reserve(d->keys->epochs, 1, &d->map))
        d->map = 0;
    d->state.depressed = d->state.latched = d->state.locked = d->state.group = 0;
    notify(d);
}
void gb_key_device_modifiers(struct gb_key_device *d, uint32_t depressed, uint32_t latched,
                             uint32_t locked, uint32_t group)
{
    if (d) {
        d->state.depressed = depressed;
        d->state.latched = latched;
        d->state.locked = locked;
        d->state.group = group;
    }
}
static uint64_t first_tick(const struct gb_key_device *d)
{
    uint64_t first;
    return ckd_add(&first, d->held.event.received_ns, (uint64_t)d->delay * 1000000) ? 0 : first;
}
void gb_key_device_repeat(struct gb_key_device *d, int32_t rate, int32_t delay)
{
    if (!d)
        return;
    d->rate = rate > 0 && delay >= 0 ? (uint32_t)rate : 0;
    d->delay = delay < 0 ? 0 : (uint32_t)delay;
    d->next_repeat = d->repeating ? first_tick(d) : 0;
    schedule(d);
}
static void sequence_gap(struct gb_key_device *d)
{
    cancel_repeat(d);
    if (!d->gap && gb_epoch_reserve(d->keys->epochs, 1, &d->state.focus))
        d->state.focus = 0;
    d->gap = true;
}
int gb_key_device_event(struct gb_key_device *d, const struct gb_pointer_snapshot *s, uint32_t code,
                        uint32_t state, uint32_t time_ms, uint32_t serial, uint64_t now)
{
    if (!d || !d->surface || !d->state.focus || !d->map || d->removed)
        return 0;
    if (state == GB_KEY_RELEASE && d->repeating && d->held.event.code == code)
        cancel_repeat(d);
    if (!s || !s->owner || d->map == d->rejected) {
        sequence_gap(d);
        return 0;
    }
    if (!s->acquire || !s->release || state > GB_KEY_REPEAT)
        return -EINVAL;
    struct queued_key q = {
        .input = d->state,
        .map = d->map,
        .event = {*s, d->surface, d->seat, now, code, state, time_ms, serial, false, false}};
    q.input.code = code;
    q.input.state = state;
    int r = push(d, &q);
    if (r)
        sequence_gap(d);
    else
        d->gap = false;
    return r;
}
int gb_key_device_text(struct gb_key_device *d, const struct gb_pointer_snapshot *s,
                       uint64_t surface, struct gb_bytes text, uint64_t now)
{
    if (!d || d->removed || !s || !s->owner || !s->acquire || !s->release || !surface ||
        (text.length && !text.data))
        return -EINVAL;
    sequence_gap(d);
    if (!text.length)
        return 0;
    if (text.length > d->keys->limits.metadata_bytes - d->keys->used)
        return -ENOSPC;
    uint8_t *copy = malloc(text.length);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, text.data, text.length);
    struct queued_key q = {.commit = {copy, text.length},
                           .event = {.snapshot = *s,
                                     .seat = d->seat,
                                     .surface = surface,
                                     .received_ns = now,
                                     .text_commit = true}};
    d->keys->used += text.length;
    int r = push(d, &q);
    if (r) {
        d->keys->used -= text.length;
        free(copy);
    }
    return r;
}
void gb_key_device_remove(struct gb_key_device **out)
{
    if (!out || !*out)
        return;
    struct gb_key_device *d = *out;
    *out = nullptr;
    gb_key_device_focus(d, 0);
    gb_key_device_map(d, -1, 0);
    d->removed = true;
}
static bool current(const struct gb_key_device *d, const struct queued_key *q)
{
    /* A dropped event breaks future Compose continuity. Older accepted keys
     * still belong to this focus until a real enter/leave or map replacement. */
    return !q->event.text_commit && d->surface && d->surface == q->event.surface &&
           q->map == d->map && q->map != d->rejected && q->input.focus >= d->focus_floor &&
           (!q->event.synthetic || (d->repeating && d->held.event.code == q->event.code &&
                                    d->held.event.serial == q->event.serial));
}
static void diagnostic(const struct gb_key_device *d, int error)
{
    fprintf(stderr, "gaybar: keyboard seat %llu input unavailable (%d)\n",
            (unsigned long long)d->seat, error);
}
static void deliver(struct gb_key_device *d, const struct queued_key *q,
                    const struct gb_key_result *r)
{
    if (!current(d, q))
        return;
    if (r->status) {
        diagnostic(d, r->status);
        return;
    }
    int accepted = d->keys->deliver(d->keys->owner, &q->event, r);
    if (accepted < 0)
        diagnostic(d, accepted);
    if (q->event.state == GB_KEY_RELEASE && d->repeating && d->held.event.code == q->event.code)
        cancel_repeat(d);
    if (q->input.focus == d->state.focus && q->event.state == GB_KEY_PRESS &&
        (r->flags & GB_KEY_REPEATABLE)) {
        cancel_repeat(d);
        if (accepted <= 0)
            return;
        d->held = *q;
        d->held.event.snapshot.acquire(q->event.snapshot.owner);
        d->repeating = true;
        d->next_repeat = first_tick(d);
    }
}
static int page(struct gb_key_device *d, const struct gb_worker_notice *n)
{
    if (n->status || n->sequence != d->sequence || n->records != 1 ||
        n->length < 4 + GB_KEY_REPLY || gb_get_u32(n->bytes) != n->length - 4 ||
        gb_get_u32(n->bytes + 4) != d->command || gb_get_u64(n->bytes + 12) != d->sent_map)
        return -EPROTO;
    int32_t status = (int32_t)gb_get_u32(n->bytes + 8);
    uint32_t count = gb_get_u32(n->bytes + 20), more = gb_get_u32(n->bytes + 24);
    struct gb_bytes bytes = {n->bytes + 4 + GB_KEY_REPLY, n->length - 4 - GB_KEY_REPLY};
    if (d->command == GB_KEY_MAP) {
        if (status > 0 || count || more || bytes.length)
            return -EPROTO;
        d->installed = status ? 0 : d->sent_map;
        if (status) {
            d->rejected = d->sent_map;
            diagnostic(d, status);
        }
    } else {
        if (status || !count || count > GB_KEY_TURN || count > d->remaining ||
            more != (count < d->remaining) || d->remaining > d->count)
            return -EPROTO;
        struct gb_key_result results[GB_KEY_TURN];
        for (uint32_t i = 0; i < count; ++i) {
            if (gb_key_result_read(bytes, &results[i]))
                return -EPROTO;
            uint32_t used = GB_KEY_RESULT + results[i].text.length;
            bytes.data += used;
            bytes.length -= used;
        }
        if (bytes.length)
            return -EPROTO;
        for (uint32_t i = 0; i < count; ++i) {
            deliver(d, &d->queue[d->first], &results[i]);
            pop(d);
        }
        d->remaining -= count;
        d->more = more != 0;
    }
    d->command = 0;
    schedule(d);
    return 0;
}
static int launch(struct gb_key_device *d, uint64_t end)
{
    struct gb_keyboards *k = d->keys;
    if (k->worker_bytes > k->limits.metadata_bytes - k->used ||
        k->limits.address_bytes > k->limits.total_address_bytes - k->address_reserved)
        return -ENOSPC;
    uint64_t epoch;
    int r = gb_epoch_reserve(k->epochs, 1, &epoch);
    if (r)
        return r;
    struct gb_preparer_limits limits = {k->limits.address_bytes,
                                        GB_KEY_HEADER + k->limits.batch_keys * GB_KEY_INPUT,
                                        k->limits.output_bytes};
    r = gb_worker_start_keyboard(&d->worker, k->reactor, epoch, k->executable, &limits, end);
    if (d->worker) {
        d->worker_policy = k->worker_policy;
        d->worker_batch = k->limits.batch_keys;
        d->worker_address = k->limits.address_bytes;
        d->worker_bytes = k->worker_bytes;
        ++k->workers;
        k->worker_storage += d->worker_bytes;
        k->address_reserved += k->limits.address_bytes;
        k->used += k->worker_bytes;
        if (gb_worker_observe(d->worker, notify, d))
            abort();
    }
    return r;
}
static int send_work(struct gb_key_device *d, uint64_t end)
{
    uint8_t header[GB_KEY_HEADER];
    enum gb_key_command cmd;
    uint64_t map = d->map;
    int r;
    if (d->more) {
        cmd = GB_KEY_NEXT;
        map = d->sent_map;
        gb_key_header_write(header, cmd, 0, map);
        r = gb_worker_invoke(d->worker, header, sizeof(header), end, &d->sequence);
    } else if (d->installed != map) {
        cmd = GB_KEY_MAP;
        gb_key_header_write(header, cmd, d->extent, map);
        r = gb_worker_invoke_resource(d->worker, header, sizeof(header), d->fd, end, &d->sequence);
    } else {
        cmd = GB_KEY_BATCH;
        uint32_t count = 1;
        while (count < d->count && count < d->worker_batch &&
               current(d, &d->queue[(d->first + count) % d->capacity]))
            ++count;
        uint8_t *bytes;
        r = gb_worker_prepare_invoke(d->worker, GB_KEY_HEADER + count * GB_KEY_INPUT, end, &bytes,
                                     &d->sequence);
        if (!r) {
            gb_key_header_write(bytes, cmd, count, map);
            for (uint32_t i = 0; i < count; ++i)
                gb_key_input_write(bytes + GB_KEY_HEADER + i * GB_KEY_INPUT,
                                   &d->queue[(d->first + i) % d->capacity].input);
            r = gb_worker_commit_invoke(d->worker);
            if (!r)
                d->remaining = count;
        }
    }
    if (!r) {
        d->sent_map = map;
        d->command = cmd;
    }
    return r;
}
static int tick(struct gb_key_device *d, uint64_t now)
{
    struct queued_key q = d->held;
    int refreshed = d->refresh(d->refresh_owner, &d->held.event, &q.event.snapshot);
    if (refreshed <= 0) {
        cancel_repeat(d);
        return refreshed;
    }
    if (!q.event.snapshot.owner || !q.event.snapshot.acquire || !q.event.snapshot.release)
        return -EPROTO;
    uint64_t first = first_tick(d);
    if (!first || now < first || !d->rate)
        return -EPROTO;
    __uint128_t elapsed = now - first;
    __uint128_t index = elapsed * d->rate / 1000000000 + 1;
    __uint128_t next = first + (index * 1000000000 + d->rate - 1) / d->rate;
    d->next_repeat = next > UINT64_MAX ? 0 : (uint64_t)next;
    q.input = d->state;
    q.input.code = q.event.code;
    q.input.state = q.event.state = GB_KEY_REPEAT;
    q.event.synthetic = true;
    q.event.time_ms += (uint32_t)((now - q.event.received_ns) / 1000000);
    q.event.received_ns = now;
    return push(d, &q);
}
static int advance(struct gb_key_device *d, uint64_t now)
{
    struct gb_keyboards *k = d->keys;
    if (d->worker) {
        if ((!d->surface || d->removed || d->retiring) && !d->aborting) {
            d->retiring = true;
            int r = gb_worker_abort(d->worker, -ECANCELED);
            if (r)
                return r;
            d->aborting = true;
        }
        int r = gb_worker_progress(d->worker);
        if (r)
            return r;
        struct gb_worker_notice n;
        while ((r = gb_worker_next(d->worker, &n)) > 0) {
            switch (n.kind) {
            case GB_WORKER_NOTICE_GPU_LOSS:
                return -EPROTO;
            case GB_WORKER_NOTICE_READY:
                if (n.status || n.records != 1 || n.length != 8 || gb_get_u32(n.bytes) != 4 ||
                    gb_get_u32(n.bytes + 4) > 1)
                    return -EPROTO;
                if (!gb_get_u32(n.bytes + 4))
                    fprintf(
                        stderr,
                        "gaybar: keyboard seat %llu has no Compose table for the selected locale\n",
                        (unsigned long long)d->seat);
                d->ready = true;
                break;
            case GB_WORKER_NOTICE_RESULT:
                if (!d->aborting && (r = page(d, &n)))
                    return r;
                break;
            case GB_WORKER_NOTICE_FAILED:
                if (!d->aborting)
                    diagnostic(d, n.status);
                d->aborting = true;
                break;
            case GB_WORKER_NOTICE_CLOSED:
                r = gb_worker_destroy(&d->worker);
                if (r)
                    return r;
                k->address_reserved -= d->worker_address;
                k->used -= d->worker_bytes;
                k->worker_storage -= d->worker_bytes;
                --k->workers;
                if (!d->removed && !d->retiring)
                    d->rejected = d->sent_map;
                if (k->space_revision < UINT64_MAX)
                    ++k->space_revision;
                d->command = 0;
                d->installed = 0;
                d->remaining = 0;
                d->retiring = d->aborting = d->more = d->ready = false;
                cancel_repeat(d);
                break;
            }
            if (!d->worker)
                break;
        }
        if (r < 0)
            return r;
    }
    if (d->command || d->aborting)
        return 0;
    if (!d->more) {
        unsigned dropped = 0;
        while (d->count) {
            struct queued_key *q = &d->queue[d->first];
            if (q->event.text_commit) {
                const struct gb_key_result r = {.text = {q->commit.data, q->commit.bytes}};
                int accepted = k->deliver(k->owner, &q->event, &r);
                if (accepted < 0)
                    diagnostic(d, accepted);
            } else if (!d->removed && current(d, q))
                break;
            pop(d);
            if (++dropped == GB_KEY_TURN) {
                notify(d);
                return 0;
            }
        }
    }
    if (d->removed) {
        if (d->worker)
            return 0;
        if (d->queued)
            return 0;
        k->used -= sizeof(*d) + d->capacity * sizeof(*d->queue);
        --k->devices;
        if (k->space_revision < UINT64_MAX)
            ++k->space_revision;
        free(d->queue);
        free(d);
        return 0;
    }
    if (!d->count) {
        schedule(d);
        return 0;
    }
    uint64_t end;
    if (ckd_add(&end, now, k->limits.timeout_ns) || end == UINT64_MAX)
        return -EOVERFLOW;
    if (!d->worker) {
        d->sent_map = d->map;
        return launch(d, end);
    }
    return d->ready ? send_work(d, end) : 0;
}
int gb_keyboards_progress(struct gb_keyboards *k, uint32_t steps)
{
    if (!k || (!k->head && !k->timers))
        return 0;
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    uint32_t work = 0;
    while (work < steps) {
        if (k->timers && k->timers->next_repeat <= now) {
            struct gb_key_device *d = k->timers;
            untime(d);
            if ((r = tick(d, now))) {
                cancel_repeat(d);
                diagnostic(d, r);
            }
        }
        struct gb_key_device *d = k->head;
        if (!d)
            break;
        k->head = d->ready_next;
        if (!k->head)
            k->tail = nullptr;
        d->queued = false;
        r = advance(d, now);
        if (r) {
            if (r == -EAGAIN || r == -EBUSY) {
                notify(d);
                return (int)(work + 1);
            }
            diagnostic(d, r);
            if (d->worker)
                d->rejected = d->sent_map;
            else {
                if (gb_epoch_reserve(k->epochs, 1, &d->state.focus))
                    d->surface = d->state.focus = 0;
                d->focus_floor = d->state.focus;
            }
            cancel_repeat(d);
            if (d->worker && !d->aborting) {
                int aborted = gb_worker_abort(d->worker, r);
                if (aborted)
                    return aborted;
                d->aborting = true;
            }
            notify(d);
        }
        ++work;
    }
    return (int)work;
}
uint64_t gb_keyboards_deadline(const struct gb_keyboards *k, uint64_t limit)
{
    return k && k->timers && k->timers->next_repeat < limit ? k->timers->next_repeat : limit;
}
int gb_keyboards_destroy(struct gb_keyboards **out)
{
    if (!out || !*out)
        return out ? 0 : -EINVAL;
    if ((*out)->devices)
        return -EBUSY;
    free(*out);
    *out = nullptr;
    return 0;
}
bool gb_keyboards_empty(const struct gb_keyboards *k)
{
    return !k || !k->devices;
}
uint64_t gb_keyboards_space_revision(const struct gb_keyboards *k)
{
    return k ? k->space_revision : 0;
}
