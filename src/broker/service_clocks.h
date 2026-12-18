#ifndef GAYBAR_SERVICE_CLOCKS_H
#define GAYBAR_SERVICE_CLOCKS_H
#include "system/epoch.h"

static int ensure_clock(struct gb_services *s, struct gb_epoch_allocator *epochs, size_t budget)
{
    if (!s->clock) {
        uint64_t epoch;
        int r = gb_epoch_reserve(epochs, 1, &epoch);
        if (!r)
            r = gb_clock_queue_create(&s->clock, s->reactor, epoch, budget);
        if (r)
            return r;
        size_t bytes = gb_clock_queue_allocation(s->clock);
        if (bytes > UINT64_MAX - s->buffer_bytes) {
            (void)gb_clock_queue_destroy(&s->clock);
            return -EOVERFLOW;
        }
        s->buffer_bytes += bytes;
        s->clock_epoch = epoch;
    }
    return 0;
}
int gb_services_grant_clock_formatted(struct gb_services *s, uint64_t owner,
                                      struct gb_epoch_allocator *epochs, size_t budget,
                                      uint32_t formatting, gb_capability *out)
{
    int r = owned(s);
    if (r || !owner || !epochs || !out ||
        (formatting & ~(GB_CLOCK_FORMAT_TIMEZONE | GB_CLOCK_FORMAT_LOCALE)))
        return r ? r : -EINVAL;
    *out = 0;
    if (budget < sizeof(struct clock_grant))
        return -ENOSPC;
    r = ensure_clock(s, epochs, budget - sizeof(struct clock_grant));
    if (r)
        return r;
    if (formatting) {
        size_t before = gb_clock_queue_allocation(s->clock);
        r = gb_clock_queue_enable_ambient(s->clock, nullptr, nullptr);
        if (r)
            return r;
        size_t delta = gb_clock_queue_allocation(s->clock) - before;
        if (delta > budget - sizeof(struct clock_grant))
            return -ENOSPC;
        if (delta > UINT64_MAX - s->buffer_bytes)
            return -EOVERFLOW;
        s->buffer_bytes += delta;
    }
    if (sizeof(struct clock_grant) > UINT64_MAX - s->buffer_bytes)
        return -EOVERFLOW;
    struct capability *cap;
    r = allocate(s, owner, GB_CAP_CLOCK, &cap);
    if (r)
        return r;
    cap->clock = calloc(1, sizeof(*cap->clock));
    if (!cap->clock) {
        (void)release(cap);
        return -ENOMEM;
    }
    cap->clock->formatting = formatting;
    cap->clock->result_length = GB_CLOCK_OBSERVATION_BYTES;
    s->buffer_bytes += sizeof(*cap->clock);
    *out = cap->handle;
    return 0;
}
int gb_services_grant_clock(struct gb_services *s, uint64_t owner,
                            struct gb_epoch_allocator *epochs, size_t budget, gb_capability *out)
{
    return gb_services_grant_clock_formatted(s, owner, epochs, budget, 0, out);
}
int gb_services_clock_set_paths(struct gb_services *s, struct gb_epoch_allocator *epochs,
                                size_t budget, const char *localtime_path, const char *locale_path)
{
    int r = owned(s);
    if (r || !epochs)
        return r ? r : -EINVAL;
    r = ensure_clock(s, epochs, budget);
    if (r)
        return r;
    size_t before = gb_clock_queue_allocation(s->clock);
    r = gb_clock_queue_enable_ambient(s->clock, localtime_path, locale_path);
    if (r)
        return r;
    size_t delta = gb_clock_queue_allocation(s->clock) - before;
    if (delta > UINT64_MAX - s->buffer_bytes)
        return -EOVERFLOW;
    s->buffer_bytes += delta;
    return 0;
}
int gb_services_clock(struct gb_services *s, uint64_t owner, gb_capability capability,
                      uint64_t operation, uint64_t source, uint64_t generation, uint64_t deadline)
{
    struct capability *cap;
    int r = lookup(s, owner, capability, &cap);
    if (r || (r = admit(cap, GB_CAP_CLOCK, operation)))
        return r;
    if (source != s->clock_epoch)
        return -ESTALE;
    cap->clock->wait = (struct gb_clock_wait){};
    r = gb_clock_queue_begin(s->clock, &cap->clock->wait, cap, generation, deadline);
    if (r)
        return r;
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->observed = 0;
    cap->status = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    ++s->operations;
    return 0;
}
static int clock_cancel(struct capability *cap)
{
    int r = gb_clock_queue_cancel(cap->services->clock, &cap->clock->wait);
    if (r)
        return r;
    cap->flags |= CANCELLED;
    cap->status = -ECANCELED;
    publish(cap);
    return 0;
}
static int clock_step(struct gb_services *s)
{
    struct gb_clock_wait *wait;
    struct gb_clock_observation observation;
    int status;
    int r = gb_clock_queue_next(s->clock, &wait, &observation, &status);
    if (r <= 0)
        return r;
    struct capability *cap = wait->owner;
    if (cap->services == s && cap->kind == GB_CAP_FRAME)
        return frame_clock_ready(cap, wait, &observation, status);
    if (cap->services != s || cap->kind != GB_CAP_CLOCK || cap->phase != ACTIVE ||
        &cap->clock->wait != wait)
        return -EPROTO;
    cap->status = (cap->flags & CANCELLED) || revoked(cap) ? -ECANCELED : status;
    if (!cap->status) {
        cap->observed = observation.monotonic_after;
        gb_clock_observation_write(cap->clock->result, &observation);
        cap->clock->result_length = GB_CLOCK_OBSERVATION_BYTES;
        if (cap->clock->formatting) {
            struct gb_bytes tz = {}, loc = {};
            if (gb_clock_queue_ambient_metadata(s->clock, &tz, &loc))
                return -EPROTO;
            uint16_t tz_len =
                (cap->clock->formatting & GB_CLOCK_FORMAT_TIMEZONE) ? (uint16_t)tz.length : 0;
            uint16_t loc_len =
                (cap->clock->formatting & GB_CLOCK_FORMAT_LOCALE) ? (uint16_t)loc.length : 0;
            uint8_t *meta = cap->clock->result + GB_CLOCK_OBSERVATION_BYTES;
            meta[0] = (uint8_t)tz_len;
            meta[1] = (uint8_t)(tz_len >> 8);
            meta[2] = (uint8_t)loc_len;
            meta[3] = (uint8_t)(loc_len >> 8);
            if (tz_len)
                memcpy(meta + GB_CLOCK_METADATA_HEADER, tz.data, tz_len);
            if (loc_len)
                memcpy(meta + GB_CLOCK_METADATA_HEADER + tz_len, loc.data, loc_len);
            cap->clock->result_length =
                GB_CLOCK_OBSERVATION_BYTES + GB_CLOCK_METADATA_HEADER + tz_len + loc_len;
        }
    }
    publish(cap);
    return 0;
}
#endif
