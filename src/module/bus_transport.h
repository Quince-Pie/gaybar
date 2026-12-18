#ifndef GAYBAR_MODULE_BUS_TRANSPORT_H
#define GAYBAR_MODULE_BUS_TRANSPORT_H
#include "sdk.h"
#include <stddef.h>

enum gb_bus_phase : uint8_t {
    GB_BUS_DOWN,
    GB_BUS_OPENING,
    GB_BUS_AUTH,
    GB_BUS_READY,
    GB_BUS_DRAINING,
    GB_BUS_STOPPED
};
struct gb_bus_options {
    size_t allocation_bytes; /* State + buffer capacities, including growth overlap. */
    uint32_t message_bytes, outgoing_bytes, authentication_bytes;
    uint64_t handshake_ns, fragment_ns, retry_min_ns, retry_max_ns;
};
struct gb_bus_packet {
    struct gb_bytes bytes;
    uint64_t generation;
    uint32_t serial, fields_end, body_offset;
    uint8_t kind, flags;
    bool big_endian;
};
/* Caller-owned, one module invocation thread. Fields are private except phase,
 * generation and error, which are observations, never authority to mutate it. */
struct gb_bus_transport {
    struct gb_module_grant endpoint, timer;
    struct gb_module_stream_connection connection;
    struct gb_bus_options options;
    struct gb_buffer input;
    uint8_t *output;
    uint32_t output_capacity, output_head, output_count;
    uint32_t input_at, scan, wanted, writing;
    uint64_t operation, generation, opening, open_cancel, open_cancel_target;
    uint64_t reading, sending, closing, timer_id, timer_cancel, timer_cancel_target;
    uint64_t timer_due, last_timer, deadline, fragment_due, retry_at, retry_delay;
    uint64_t observed, wake_at;
    size_t allocation, peak;
    uint8_t guid[16];
    enum gb_bus_phase phase;
    uint8_t auth_reply;
    int error;
    bool stopping, closed, loan, challenged, write_turn, wake_ready;
};
/* When offer returns EAGAIN and output is idle, request a credit/output-space
 * continuation. Otherwise drive owns the pending output and its wakeup. */
static inline bool gb_bus_transport_output_idle(const struct gb_bus_transport *bus)
{
    return bus && !bus->sending && !bus->output_count;
}
/* Grants must be one endpoint and one timer, already scoped by the module. */
int gb_bus_transport_init(struct gb_bus_transport *bus, struct gb_module_grant endpoint,
                          struct gb_module_grant timer, const struct gb_bus_options *options);
/* Copies a complete caller-produced byte sequence atomically. EAGAIN means
 * queued bytes must drain; EMSGSIZE means the sequence exceeds the queue limit.
 * Data is disjoint from transport-owned storage. No pointer survives the call. */
int gb_bus_transport_send(struct gb_bus_transport *bus, struct gb_bytes bytes);
/* Bytes that could be offered in the next native request on this invocation.
 * A caller may defer constructing a message while this is zero. */
uint32_t gb_bus_transport_offer_space(const struct gb_bus_transport *bus);
/* Commit a caller-validated message to its first native write in this call.
 * The caller retains unoffered RPCs in its own ownership queue, where they can
 * be canceled/revalidated without modifying an already started byte stream.
 * minimum is 1 for one possibly fragmented message, or bytes.length for a batch
 * whose messages must all be offered together. EAGAIN publishes nothing. */
int gb_bus_transport_offer(struct gb_bus_transport *bus, struct gb_bytes bytes, uint32_t minimum);
/* Zero offers the complete prefix and at least one method byte in one native
 * write. One leaves both unoffered for separate writes under the same quotas. */
int gb_bus_transport_offer_pair(struct gb_bus_transport *bus, struct gb_bytes prefix,
                                struct gb_bytes method);
/* Reset reconnect backoff only after the caller has validated the bus handshake,
 * e.g. its Hello reply. Authentication alone is not a successful session. */
int gb_bus_transport_confirm(struct gb_bus_transport *bus);
int gb_bus_transport_accept(struct gb_bus_transport *bus, const struct gb_record_view *event,
                            uint64_t now);
/* 1 lends a complete packet until consume/disconnect/stop. 0 needs other work;
 * EINPROGRESS exhausted the supplied authentication-byte budget. Fixed-header
 * facts and header padding are validated; variable fields/body still require
 * their checked codec. Do not accept another event while the loan is active. */
int gb_bus_transport_next(struct gb_bus_transport *bus, struct gb_bus_packet *packet, uint64_t now,
                          uint32_t byte_budget);
int gb_bus_transport_consume(struct gb_bus_transport *bus);
/* 1 needs a credit/output-space or bounded-work continuation; 0 is waiting for
 * external events. Reserve 20 reply bytes for the caller's continuation record. */
int gb_bus_transport_drive(struct gb_bus_transport *bus, uint64_t now, uint32_t operations);
void gb_bus_transport_wake_at(struct gb_bus_transport *bus, uint64_t deadline);
bool gb_bus_transport_take_wake(struct gb_bus_transport *bus);
void gb_bus_transport_disconnect(struct gb_bus_transport *bus, int error, uint64_t now);
void gb_bus_transport_stop(struct gb_bus_transport *bus, uint64_t now);
/* Ends guest memory ownership. Caller must be retiring the provider (the broker
 * revokes its grants), or have drained stop to GB_BUS_STOPPED. */
void gb_bus_transport_release(struct gb_bus_transport *bus);
#endif
