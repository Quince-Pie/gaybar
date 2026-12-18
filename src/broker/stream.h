#ifndef GAYBAR_BROKER_STREAM_H
#define GAYBAR_BROKER_STREAM_H
#include "protocol/value.h"
#include "reactor/dispatch.h"
#include <sys/socket.h>

struct gb_stream;
enum gb_stream_direction : uint8_t { GB_STREAM_CONNECT, GB_STREAM_READ, GB_STREAM_WRITE };
struct gb_stream_options {
    uint64_t owner, generation, connect_operation, deadline_ns;
    uint32_t receive_bytes, send_bytes;
    uint32_t socket_receive_bytes, socket_send_bytes; /* Zero keeps kernel defaults. */
    bool no_delay;                                    /* TCP_NODELAY; requires an IP endpoint. */
    bool defer_receive; /* Connector only: prepare_receive must precede the first read. */
};
struct gb_stream_result {
    uint64_t generation, operation, observed_ns;
    struct gb_bytes bytes; /* Receive lease, valid until the exact acknowledgment. */
    uint32_t transferred;  /* Bytes accepted by send, even on cancellation/error. */
    int status;
    enum gb_stream_direction direction;
    bool eof;
};
struct gb_stream_status {
    uint64_t generation, retry_at;
    size_t allocation;
    int failure, retry_error;
    bool connected, stopping, closed, runnable;
};
/* Native mechanism, not an endpoint authorization boundary. The broker supplies
 * an already authorized/resolved AF_UNIX/AF_INET/AF_INET6 address and a fresh
 * generation. Copies address, reserves receive storage, then uses raw SOCKET and
 * CONNECT. No DNS, TLS or automatic reconnect is hidden here. Partial admission
 * may return a nonnull owner: stop, progress, acknowledge results, then destroy.
 * API and reference ownership belong to the creating reactor thread. */
int gb_stream_start(struct gb_stream **out, struct gb_reactor *reactor,
                    const struct sockaddr *address, uint32_t address_bytes,
                    const struct gb_stream_options *options);
int gb_stream_initial_allocation(const struct gb_stream_options *options, size_t *bytes);
int gb_stream_prepare_receive(struct gb_stream *stream, size_t allocation_limit);
int gb_stream_address(const struct gb_stream *stream, struct sockaddr_storage *address,
                      uint32_t *address_bytes);
/* Native observer only: enqueue parent work, never call stream APIs from the
 * callback. Registration immediately notifies. Owner remains borrowed until
 * replacement/detachment or destruction. Kernel and local progress changes
 * notify so a registry need not scan all connections for runnable work. */
int gb_stream_observe(struct gb_stream *stream, void (*notify)(void *), void *owner);
/* Independent receive and send lanes, each with one operation/result lease.
 * IDs are strictly increasing per lane; a well-formed authorized attempt consumes
 * its ID even on resource/state rejection. Write copies input on success; short
 * sends resume its suffix before another write can be accepted. Zero-byte writes
 * are valid. Peer read EOF is sticky and independent of the send direction.
 * Send storage grows from accepted requests up to its declared ceiling and is
 * reused after acknowledgment. */
int gb_stream_read(struct gb_stream *stream, uint64_t operation);
int gb_stream_write(struct gb_stream *stream, uint64_t operation, struct gb_bytes bytes);
/* Shared-budget adapter: bounds this stream's complete owned allocation during
 * send admission, including receive/metadata and geometric spare capacity. */
int gb_stream_write_quota(struct gb_stream *stream, uint64_t operation, struct gb_bytes bytes,
                          size_t allocation_bytes);
/* Resumable producer path. Prepare accepts an operation, but no socket send
 * starts until all bytes have been supplied. Each part is copied synchronously;
 * callers choose their byte work budget and must finish or cancel the operation.
 * An interrupted preparation reports zero transferred bytes. */
int gb_stream_write_prepare(struct gb_stream *stream, uint64_t operation, uint32_t bytes,
                            size_t allocation_bytes);
int gb_stream_write_part(struct gb_stream *stream, uint64_t operation, struct gb_bytes bytes);
int gb_stream_cancel(struct gb_stream *stream, enum gb_stream_direction direction,
                     uint64_t operation);
int gb_stream_progress(struct gb_stream *stream);
int gb_stream_next(struct gb_stream *stream, struct gb_stream_result *result);
int gb_stream_ack(struct gb_stream *stream, enum gb_stream_direction direction, uint64_t operation);
int gb_stream_stop(struct gb_stream *stream, int reason);
int gb_stream_status(const struct gb_stream *stream, struct gb_stream_status *status);
/* CLOSED proves kernel/descriptor retirement. Delivered/result leases still
 * prevent destruction until acknowledged; close errors consume descriptor IDs. */
int gb_stream_destroy(struct gb_stream **stream);
#endif
