#include "bus_transport.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint64_t never = UINT64_MAX;
static constexpr uint32_t message_max = UINT32_C(1) << 27;
static constexpr uint32_t array_max = UINT32_C(1) << 26;
static const uint8_t auth_start[] = "\0AUTH EXTERNAL\r\n";
enum : uint8_t { AUTH_NONE, AUTH_DATA, AUTH_BEGIN, AUTH_ERROR };

static uint64_t after(uint64_t now, uint64_t delay)
{
    uint64_t value;
    return ckd_add(&value, now, delay) || value == never ? never - 1 : value;
}
static uint32_t word(const uint8_t *p, bool big)
{
    return big ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
               : gb_get_u32(p);
}
static uint32_t grown(uint32_t old, uint32_t need, uint32_t limit)
{
    uint32_t size = old ? old : 64;
    if (size > limit)
        size = limit;
    while (size < need)
        size = size > limit / 2 ? limit : size * 2;
    return size;
}
static int allocate(struct gb_bus_transport *b, uint32_t size, uint8_t **out)
{
    size_t total;
    if (ckd_add(&total, b->allocation, size))
        return -GB_EOVERFLOW;
    if (total > b->options.allocation_bytes)
        return -GB_ENOSPC;
    uint8_t *data = malloc(size);
    if (!data)
        return -GB_ENOMEM;
    b->allocation = total;
    if (total > b->peak)
        b->peak = total;
    *out = data;
    return 0;
}
static int reserve_input(struct gb_bus_transport *b, uint32_t need)
{
    if (need > b->input.limit)
        return -GB_EMSGSIZE;
    if (need <= b->input.capacity)
        return 0;
    uint32_t capacity = grown(b->input.capacity, need, b->input.limit);
    uint8_t *data;
    int r = allocate(b, capacity, &data);
    if (r)
        return r;
    if (b->input.length)
        memcpy(data, b->input.data, b->input.length);
    free(b->input.data);
    b->allocation -= b->input.capacity;
    b->input.data = data;
    b->input.capacity = capacity;
    return 0;
}
static int reserve_output(struct gb_bus_transport *b, uint32_t length)
{
    if (length > b->options.outgoing_bytes)
        return -GB_EMSGSIZE;
    uint32_t need;
    if (ckd_add(&need, b->output_count, length) || need > b->options.outgoing_bytes)
        return -GB_EAGAIN;
    if (need > b->output_capacity) {
        uint32_t capacity = grown(b->output_capacity, need, b->options.outgoing_bytes);
        uint8_t *data;
        int r = allocate(b, capacity, &data);
        if (r)
            return r;
        uint32_t first = b->output_capacity - b->output_head;
        if (first > b->output_count)
            first = b->output_count;
        if (first)
            memcpy(data, b->output + b->output_head, first);
        if (b->output_count > first)
            memcpy(data + first, b->output, b->output_count - first);
        free(b->output);
        b->allocation -= b->output_capacity;
        b->output = data;
        b->output_capacity = capacity;
        b->output_head = 0;
    }
    return 0;
}
static int enqueue(struct gb_bus_transport *b, struct gb_bytes bytes)
{
    if (bytes.length && !bytes.data)
        return -GB_EINVAL;
    int r = reserve_output(b, bytes.length);
    if (r)
        return r;
    if (bytes.length) {
        uint32_t at = (uint32_t)(((uint64_t)b->output_head + b->output_count) % b->output_capacity);
        uint32_t first = b->output_capacity - at;
        if (first > bytes.length)
            first = bytes.length;
        memcpy(b->output + at, bytes.data, first);
        if (bytes.length > first)
            memcpy(b->output, bytes.data + first, bytes.length - first);
    }
    b->output_count += bytes.length;
    return 0;
}
int gb_bus_transport_init(struct gb_bus_transport *b, struct gb_module_grant endpoint,
                          struct gb_module_grant timer, const struct gb_bus_options *o)
{
    if (!b || !o || endpoint.kind != GB_CAP_ENDPOINT || timer.kind != GB_CAP_TIMER ||
        !endpoint.capability || !timer.capability || endpoint.capability == timer.capability ||
        !endpoint.limit || o->allocation_bytes < sizeof(*b) || o->message_bytes < 16 ||
        o->message_bytes > message_max || o->outgoing_bytes < sizeof(auth_start) - 1 ||
        o->authentication_bytes < 35 || !o->handshake_ns || !o->fragment_ns || !o->retry_min_ns ||
        o->retry_min_ns > o->retry_max_ns || o->retry_min_ns < timer.limit ||
        o->handshake_ns < timer.limit || o->fragment_ns < timer.limit)
        return -GB_EINVAL;
    *b = (struct gb_bus_transport){.endpoint = endpoint,
                                   .timer = timer,
                                   .options = *o,
                                   .phase = GB_BUS_DOWN,
                                   .allocation = sizeof(*b),
                                   .peak = sizeof(*b),
                                   .retry_delay = o->retry_min_ns,
                                   .fragment_due = never,
                                   .wake_at = never,
                                   .timer_due = never,
                                   .write_turn = true};
    return 0;
}
int gb_bus_transport_send(struct gb_bus_transport *b, struct gb_bytes bytes)
{
    if (!b)
        return -GB_EINVAL;
    if (b->phase != GB_BUS_READY || b->stopping)
        return -GB_ESHUTDOWN;
    return enqueue(b, bytes);
}
uint32_t gb_bus_transport_offer_space(const struct gb_bus_transport *b)
{
    if (!b || b->phase != GB_BUS_READY || b->stopping || b->sending || b->output_count ||
        !gb_module_request_credits())
        return 0;
    uint32_t available = gb_module_output_available();
    /* A stream-write record and the continuation for a fragmented message. */
    uint32_t space = available > 44 ? available - 44 : 0;
    return space < b->connection.send_bytes ? space : b->connection.send_bytes;
}
static int issue_offer(struct gb_bus_transport *b, uint32_t size)
{
    int r = gb_module_stream_write(b->connection.write, b->operation + 1,
                                   (struct gb_bytes){b->output, size});
    if (r) {
        b->output_count = b->output_head = 0;
        return r;
    }
    b->sending = ++b->operation;
    b->writing = size;
    b->write_turn = false;
    return 0;
}
int gb_bus_transport_offer(struct gb_bus_transport *b, struct gb_bytes bytes, uint32_t minimum)
{
    if (!b || !bytes.data || !minimum || minimum > bytes.length)
        return -GB_EINVAL;
    if (b->phase != GB_BUS_READY || b->stopping)
        return -GB_ESHUTDOWN;
    if (minimum > b->connection.send_bytes || bytes.length > b->options.outgoing_bytes)
        return -GB_EMSGSIZE;
    uint32_t space = gb_bus_transport_offer_space(b);
    if (space < minimum)
        return -GB_EAGAIN;
    uint32_t size = bytes.length < space ? bytes.length : space;
    if (b->operation == UINT64_MAX)
        return -GB_EOVERFLOW;
    int r = enqueue(b, bytes);
    if (r)
        return r;
    /* The empty ring is contiguous after its preceding write or retirement. */
    return issue_offer(b, size);
}
int gb_bus_transport_offer_pair(struct gb_bus_transport *b, struct gb_bytes prefix,
                                struct gb_bytes method)
{
    if (!b || !prefix.data || !prefix.length || !method.data || !method.length)
        return -GB_EINVAL;
    if (b->phase != GB_BUS_READY || b->stopping)
        return -GB_ESHUTDOWN;
    uint32_t space = gb_bus_transport_offer_space(b), total;
    if (!space)
        return -GB_EAGAIN;
    if (space <= prefix.length || ckd_add(&total, prefix.length, method.length) ||
        total > b->options.outgoing_bytes)
        return 1;
    if (b->operation == UINT64_MAX)
        return -GB_EOVERFLOW;
    int r = reserve_output(b, total);
    if (r == -GB_ENOSPC || r == -GB_ENOMEM)
        return 1;
    if (r)
        return r;
    b->output_head = 0;
    memcpy(b->output, prefix.data, prefix.length);
    memcpy(b->output + prefix.length, method.data, method.length);
    b->output_count = total;
    r = issue_offer(b, total < space ? total : space);
    return r == -GB_ENOMEM || r == -GB_ENOSPC ? 1 : r;
}
int gb_bus_transport_confirm(struct gb_bus_transport *b)
{
    if (!b)
        return -GB_EINVAL;
    if (b->phase != GB_BUS_READY || b->stopping)
        return -GB_ESHUTDOWN;
    b->retry_delay = b->options.retry_min_ns;
    return 0;
}
void gb_bus_transport_disconnect(struct gb_bus_transport *b, int error, uint64_t now)
{
    if (!b || b->phase == GB_BUS_STOPPED)
        return;
    if (b->phase != GB_BUS_DRAINING) {
        b->error = error < 0 ? error : -GB_EIO;
        b->retry_at = after(now, b->retry_delay);
        b->retry_delay = b->retry_delay > b->options.retry_max_ns / 2 ? b->options.retry_max_ns
                                                                      : b->retry_delay * 2;
        b->phase = GB_BUS_DRAINING;
    }
    b->loan = false;
    b->fragment_due = b->wake_at = never;
}
void gb_bus_transport_stop(struct gb_bus_transport *b, uint64_t now)
{
    if (!b)
        return;
    b->stopping = true;
    gb_bus_transport_disconnect(b, -GB_ECANCELED, now);
}
void gb_bus_transport_wake_at(struct gb_bus_transport *b, uint64_t deadline)
{
    if (b)
        b->wake_at = deadline;
}
bool gb_bus_transport_take_wake(struct gb_bus_transport *b)
{
    bool ready = b && b->wake_ready;
    if (b)
        b->wake_ready = false;
    return ready;
}
static void retire_connection(struct gb_bus_transport *b)
{
    if (b->phase != GB_BUS_DRAINING || b->opening || b->open_cancel || b->reading || b->sending ||
        b->closing || (b->connection.control && !b->closed))
        return;
    b->connection = (struct gb_module_stream_connection){};
    b->input.length = b->input_at = b->scan = b->wanted = 0;
    b->output_count = b->output_head = b->writing = 0;
    b->auth_reply = AUTH_NONE;
    b->challenged = b->closed = b->loan = false;
    b->phase = b->stopping ? (b->timer_id || b->timer_cancel ? GB_BUS_DRAINING : GB_BUS_STOPPED)
                           : GB_BUS_DOWN;
}
static int line(struct gb_bus_transport *b, const uint8_t *p, uint32_t length)
{
    if ((length == 4 && !memcmp(p, "DATA", 4)) || (length == 5 && !memcmp(p, "DATA ", 5))) {
        if (b->challenged)
            return -GB_EPROTO;
        b->challenged = true;
        b->auth_reply = AUTH_DATA;
    } else if (length >= 3 && !memcmp(p, "OK ", 3)) {
        if (length != 35)
            return -GB_EPROTO;
        for (uint32_t i = 0; i < 32; ++i) {
            uint8_t c = p[i + 3];
            unsigned n = c >= '0' && c <= '9'   ? (unsigned)(c - '0')
                         : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a') + 10
                         : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A') + 10
                                                : 16;
            if (n == 16)
                return -GB_EPROTO;
            if (!(i & 1))
                b->guid[i / 2] = (uint8_t)(n << 4);
            else
                b->guid[i / 2] |= (uint8_t)n;
        }
        b->auth_reply = AUTH_BEGIN;
    } else if ((length >= 8 && !memcmp(p, "REJECTED", 8) && (length == 8 || p[8] == ' ')) ||
               (length >= 5 && !memcmp(p, "ERROR", 5) && (length == 5 || p[5] == ' ')))
        return -GB_EACCES;
    else
        b->auth_reply = AUTH_ERROR; /* Current protocol: answer unknown commands with ERROR. */
    return 0;
}
static int authentication(struct gb_bus_transport *b, uint32_t *budget)
{
    while (b->phase == GB_BUS_AUTH) {
        if (b->auth_reply) {
            struct gb_bytes reply = b->auth_reply == AUTH_DATA    ? GB_BYTES_LITERAL("DATA\r\n")
                                    : b->auth_reply == AUTH_BEGIN ? GB_BYTES_LITERAL("BEGIN\r\n")
                                                                  : GB_BYTES_LITERAL("ERROR\r\n");
            int r = enqueue(b, reply);
            if (r == -GB_EAGAIN)
                return 0;
            if (r)
                return r;
            if (b->auth_reply == AUTH_BEGIN) {
                b->phase = GB_BUS_READY;
                b->error = 0;
            }
            b->auth_reply = AUTH_NONE;
            continue;
        }
        while (b->scan < b->input.length) {
            if (!*budget)
                return -GB_EINPROGRESS;
            --*budget;
            uint32_t at = b->scan++;
            uint8_t c = b->input.data[at];
            if (!c || c > 127 || (c < 32 && c != '\r' && c != '\n'))
                return -GB_EPROTO;
            if (b->scan - b->input_at > (uint64_t)b->options.authentication_bytes + 2)
                return -GB_EMSGSIZE;
            if (c != '\n')
                continue;
            if (at == b->input_at || b->input.data[at - 1] != '\r')
                return -GB_EPROTO;
            int r = line(b, b->input.data + b->input_at, at - b->input_at - 1);
            if (r)
                return r;
            b->input_at = b->scan;
            break;
        }
        if (!b->auth_reply)
            return 0;
    }
    return 0;
}
static int prepare(struct gb_bus_transport *b)
{
    uint32_t have = b->input.length - b->input_at;
    if (have < 16)
        return 0;
    const uint8_t *p = b->input.data + b->input_at;
    if ((p[0] != 'l' && p[0] != 'B') || !p[1] || p[3] != 1)
        return -GB_EPROTO;
    bool big = p[0] == 'B';
    uint32_t fields = word(p + 12, big), body = word(p + 4, big);
    if (!word(p + 8, big) || fields > array_max)
        return -GB_EPROTO;
    uint64_t size = 16 + (((uint64_t)fields + 7) & ~UINT64_C(7)) + body;
    if (size > message_max)
        return -GB_EPROTO;
    if (size > b->options.message_bytes)
        return -GB_EMSGSIZE;
    b->wanted = (uint32_t)size;
    return 0;
}
int gb_bus_transport_next(struct gb_bus_transport *b, struct gb_bus_packet *packet, uint64_t now,
                          uint32_t byte_budget)
{
    if (!b || !packet || !byte_budget)
        return -GB_EINVAL;
    if (b->loan)
        return -GB_EBUSY;
    if (b->phase == GB_BUS_AUTH) {
        int r = authentication(b, &byte_budget);
        if (r == -GB_EINPROGRESS)
            return r;
        if (r) {
            gb_bus_transport_disconnect(b, r, now);
            return 0;
        }
    }
    if (b->phase != GB_BUS_READY)
        return 0;
    int r = b->wanted ? 0 : prepare(b);
    if (r) {
        gb_bus_transport_disconnect(b, r, now);
        return 0;
    }
    uint32_t have = b->input.length - b->input_at;
    if (!b->wanted || have < b->wanted) {
        if (have && b->fragment_due == never)
            b->fragment_due = after(b->observed, b->options.fragment_ns);
        return 0;
    }
    const uint8_t *p = b->input.data + b->input_at;
    bool big = p[0] == 'B';
    uint32_t fields_end = 16 + word(p + 12, big), body_offset = (fields_end + 7) & ~UINT32_C(7);
    for (uint32_t i = fields_end; i < body_offset; ++i)
        if (p[i]) {
            gb_bus_transport_disconnect(b, -GB_EPROTO, now);
            return 0;
        }
    *packet = (struct gb_bus_packet){.bytes = {p, b->wanted},
                                     .generation = b->generation,
                                     .serial = word(p + 8, big),
                                     .fields_end = fields_end,
                                     .body_offset = body_offset,
                                     .kind = p[1],
                                     .flags = p[2],
                                     .big_endian = big};
    b->loan = true;
    b->fragment_due = never;
    return 1;
}
int gb_bus_transport_consume(struct gb_bus_transport *b)
{
    if (!b || !b->loan)
        return -GB_EINVAL;
    b->input_at += b->wanted;
    b->wanted = 0;
    b->loan = false;
    if (b->input_at == b->input.length)
        b->input_at = b->input.length = b->scan = 0;
    return 0;
}
int gb_bus_transport_accept(struct gb_bus_transport *b, const struct gb_record_view *event,
                            uint64_t now)
{
    if (!b || !event)
        return -GB_EINVAL;
    if (b->loan)
        return -GB_EBUSY;
    if (event->kind == GB_EVENT_TIMER) {
        const uint8_t *p = event->payload.data;
        if (event->payload.length != 20 || !p || gb_get_u64(p) != b->timer.capability ||
            !b->timer_id || event->operation != b->timer_id)
            return -GB_EPROTO;
        int status = (int32_t)gb_get_u32(p + 16);
        if (status > 0)
            return -GB_EPROTO;
        b->timer_id = 0;
        if (!status)
            b->last_timer = gb_get_u64(p + 8);
        else if (!(status == -GB_ECANCELED && event->operation == b->timer_cancel_target))
            return status;
        return 0;
    }
    if (event->kind == GB_EVENT_CANCEL) {
        struct gb_module_cancel_result r;
        int e = gb_module_cancel_event(event, &r);
        if (e)
            return e;
        if (r.capability == b->endpoint.capability && b->open_cancel &&
            r.operation == b->open_cancel && r.target == b->open_cancel_target)
            b->open_cancel = 0;
        else if (r.capability == b->timer.capability && b->timer_cancel &&
                 r.operation == b->timer_cancel && r.target == b->timer_cancel_target)
            b->timer_cancel = 0;
        else
            return -GB_EPROTO;
        if (r.status && r.status != -GB_ENOENT && r.status != -GB_ESTALE)
            return r.status;
        retire_connection(b);
        return 0;
    }
    struct gb_module_stream_result r;
    int e = gb_module_stream_event(event, &r);
    if (e)
        return e;
    if (r.kind == GB_EVENT_STREAM_OPEN) {
        if (!b->opening || r.operation != b->opening || r.capability != b->endpoint.capability)
            return -GB_EPROTO;
        b->opening = 0;
        if (!r.status) {
            b->connection = r.connection;
            b->closed = false;
            uint32_t maximum = b->options.message_bytes > b->options.authentication_bytes
                                   ? b->options.message_bytes
                                   : b->options.authentication_bytes;
            if (ckd_add(&b->input.limit, maximum, r.connection.receive_bytes))
                e = -GB_EOVERFLOW;
            if (!e && b->generation == UINT64_MAX)
                e = -GB_EOVERFLOW;
            if (!e)
                ++b->generation;
        }
        if (b->phase != GB_BUS_DRAINING) {
            if (r.status || e)
                gb_bus_transport_disconnect(b, r.status ? r.status : e, now);
            else {
                b->phase = GB_BUS_AUTH;
                e = enqueue(b, (struct gb_bytes){auth_start, sizeof(auth_start) - 1});
                if (e)
                    gb_bus_transport_disconnect(b, e, now);
            }
        }
        if (e)
            return e;
    } else if (r.kind == GB_EVENT_STREAM_READ) {
        if (!b->reading || r.operation != b->reading || r.capability != b->connection.read)
            return -GB_EPROTO;
        b->reading = 0;
        if (b->phase != GB_BUS_DRAINING) {
            if (r.status || !r.bytes.length)
                gb_bus_transport_disconnect(b, r.status ? r.status : -GB_EPIPE, now);
            else {
                uint32_t length;
                if (r.bytes.length > b->connection.receive_bytes ||
                    ckd_add(&length, b->input.length, r.bytes.length))
                    return -GB_EPROTO;
                e = reserve_input(b, length);
                if (e)
                    gb_bus_transport_disconnect(b, e, now);
                else {
                    memcpy(b->input.data + b->input.length, r.bytes.data, r.bytes.length);
                    b->input.length = length;
                    b->observed = r.observed_ns;
                }
            }
        }
    } else if (r.kind == GB_EVENT_STREAM_WRITE) {
        if (!b->sending || r.operation != b->sending || r.capability != b->connection.write ||
            r.transferred > b->writing)
            return -GB_EPROTO;
        b->sending = 0;
        b->output_head =
            (uint32_t)(((uint64_t)b->output_head + r.transferred) % b->output_capacity);
        b->output_count -= (uint32_t)r.transferred;
        if (b->phase != GB_BUS_DRAINING && (r.status || !r.transferred))
            gb_bus_transport_disconnect(b, r.status ? r.status : -GB_EIO, now);
        if (!b->output_count)
            b->output_head = 0;
    } else if (r.kind == GB_EVENT_STREAM_CLOSE) {
        if (!b->closing || r.operation != b->closing || r.capability != b->connection.control)
            return -GB_EPROTO;
        b->closing = 0;
        b->closed = true;
    } else
        return -GB_EPROTO;
    retire_connection(b);
    return 0;
}
static uint64_t timer_due(struct gb_bus_transport *b)
{
    uint64_t due = never;
    if (b->phase == GB_BUS_OPENING || b->phase == GB_BUS_AUTH)
        due = b->deadline;
    if (b->phase == GB_BUS_READY) {
        due = b->fragment_due;
        if (b->wake_at < due)
            due = b->wake_at;
    }
    if (b->phase == GB_BUS_DOWN && b->retry_at < due)
        due = b->retry_at;
    if (due != never && b->last_timer) {
        uint64_t minimum = after(b->last_timer, b->timer.limit);
        if (due < minimum)
            due = minimum;
    }
    return due;
}
static bool need_read(const struct gb_bus_transport *b)
{
    if (b->reading || b->loan)
        return false;
    if (b->phase == GB_BUS_AUTH)
        return !b->auth_reply && b->scan == b->input.length;
    if (b->phase != GB_BUS_READY)
        return false;
    uint32_t have = b->input.length - b->input_at;
    return b->wanted ? have < b->wanted : have < 16;
}
static bool local_work(const struct gb_bus_transport *b)
{
    if (b->phase == GB_BUS_AUTH)
        return b->auth_reply ? b->options.outgoing_bytes - b->output_count >=
                                   (b->auth_reply == AUTH_DATA ? 6U : 7U)
                             : b->scan < b->input.length;
    if (b->phase != GB_BUS_READY || b->loan)
        return false;
    uint32_t have = b->input.length - b->input_at;
    return b->wanted ? have >= b->wanted : have >= 16;
}
int gb_bus_transport_drive(struct gb_bus_transport *b, uint64_t now, uint32_t budget)
{
    if (!b || !budget)
        return -GB_EINVAL;
    if (b->loan)
        return -GB_EBUSY;
    if ((b->phase == GB_BUS_OPENING || b->phase == GB_BUS_AUTH) && now >= b->deadline)
        gb_bus_transport_disconnect(b, -GB_ETIMEDOUT, now);
    uint32_t buffered = b->input.length - b->input_at;
    bool incomplete = b->wanted ? buffered < b->wanted : buffered < 16;
    if (b->phase == GB_BUS_READY && b->fragment_due != never && now >= b->fragment_due &&
        incomplete)
        gb_bus_transport_disconnect(b, -GB_ETIMEDOUT, now);
    if (b->wake_at != never && now >= b->wake_at) {
        b->wake_at = never;
        b->wake_ready = true;
    }
    retire_connection(b);
    for (;;) {
        enum {
            NOTHING,
            OPEN_CANCEL,
            CLOSE,
            TIMER_CANCEL,
            OPEN,
            TIMER,
            READ,
            WRITE
        } action = NOTHING;
        uint64_t due = timer_due(b);
        bool read = need_read(b);
        bool write =
            (b->phase == GB_BUS_AUTH || b->phase == GB_BUS_READY) && !b->sending && b->output_count;
        if (b->phase == GB_BUS_DRAINING && b->opening && !b->open_cancel &&
            b->open_cancel_target != b->opening)
            action = OPEN_CANCEL;
        else if (b->phase == GB_BUS_DRAINING && b->connection.control && !b->closed && !b->closing)
            action = CLOSE;
        else if (b->timer_id && due != b->timer_due && !b->timer_cancel &&
                 b->timer_cancel_target != b->timer_id)
            action = TIMER_CANCEL;
        else if (b->phase == GB_BUS_DOWN && now >= b->retry_at)
            action = OPEN;
        else if (!b->timer_id && !b->timer_cancel && due != never)
            action = TIMER;
        else if (write && (!read || b->write_turn))
            action = WRITE;
        else if (read)
            action = READ;
        if (action == NOTHING)
            return local_work(b) ? 1 : 0;
        uint32_t space_needed = action == CLOSE || action == READ ? 44 : action == WRITE ? 45 : 52;
        if (!budget || !gb_module_request_credits() || gb_module_output_available() < space_needed)
            return 1;
        if (b->operation == UINT64_MAX)
            return -GB_EOVERFLOW;
        uint64_t id = b->operation + 1;
        int r = 0;
        switch (action) {
        case OPEN_CANCEL:
            r = gb_module_cancel(b->endpoint.capability, id, b->opening);
            if (!r) {
                b->open_cancel = id;
                b->open_cancel_target = b->opening;
            }
            break;
        case CLOSE:
            r = gb_module_stream_close(b->connection.control, id);
            if (!r)
                b->closing = id;
            break;
        case TIMER_CANCEL:
            r = gb_module_cancel(b->timer.capability, id, b->timer_id);
            if (!r) {
                b->timer_cancel = id;
                b->timer_cancel_target = b->timer_id;
            }
            break;
        case OPEN:
            r = gb_module_stream_open(b->endpoint.capability, id);
            if (!r) {
                b->opening = id;
                b->phase = GB_BUS_OPENING;
                b->deadline = after(now, b->options.handshake_ns);
                b->write_turn = true;
            }
            break;
        case TIMER:
            r = gb_module_timer(b->timer.capability, id, due);
            if (!r) {
                b->timer_id = id;
                b->timer_due = due;
            }
            break;
        case READ: {
            if (b->input_at) {
                uint32_t left = b->input.length - b->input_at;
                memmove(b->input.data, b->input.data + b->input_at, left);
                b->scan = b->scan >= b->input_at ? b->scan - b->input_at : 0;
                b->input.length = left;
                b->input_at = 0;
            }
            uint32_t need;
            if (ckd_add(&need, b->input.length, b->connection.receive_bytes))
                r = -GB_EOVERFLOW;
            else
                r = reserve_input(b, need);
            if (r) {
                gb_bus_transport_disconnect(b, r, now);
                retire_connection(b);
                continue;
            }
            r = gb_module_stream_read(b->connection.read, id);
            if (!r) {
                b->reading = id;
                b->write_turn = true;
            }
            break;
        }
        case WRITE: {
            uint32_t n = b->output_capacity - b->output_head;
            if (n > b->output_count)
                n = b->output_count;
            if (n > b->connection.send_bytes)
                n = b->connection.send_bytes;
            uint32_t space = gb_module_output_available() - 44;
            if (n > space)
                n = space;
            r = gb_module_stream_write(b->connection.write, id,
                                       (struct gb_bytes){b->output + b->output_head, n});
            if (!r) {
                b->sending = id;
                b->writing = n;
                b->write_turn = false;
            }
            break;
        }
        default:
            break;
        }
        if (r == -GB_EAGAIN)
            return 1;
        if (r)
            return r;
        b->operation = id;
        --budget;
    }
}
void gb_bus_transport_release(struct gb_bus_transport *b)
{
    if (!b)
        return;
    free(b->input.data);
    free(b->output);
    *b = (struct gb_bus_transport){};
}
