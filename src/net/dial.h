#ifndef GAYBAR_NET_DIAL_H
#define GAYBAR_NET_DIAL_H
#include "broker/stream.h"
#include "service.h"
#include "system/epoch.h"

/* A selected peer. path_fd >= 0 pins a filesystem Unix socket inode; its address
 * is rebuilt from the privately duplicated descriptor for each new connection.
 * Other peers preserve the exact selected IP or abstract Unix address. */
struct gb_peer {
    struct sockaddr_storage address;
    uint32_t address_bytes;
    int path_fd;
};
void gb_peer_destroy(struct gb_peer *peer);
enum gb_dial_kind : uint8_t { GB_DIAL_PEER, GB_DIAL_HOST, GB_DIAL_PATH };
struct gb_dial_target {
    enum gb_dial_kind kind;
    union {
        struct gb_peer peer;
        struct {
            struct gb_bytes name;
            uint16_t port;
        } host;
        struct {
            const char *name;
            int directory;
            uint64_t resolve;
        } path;
    };
};
struct gb_dial_options {
    struct gb_stream_options stream;
    const char *resolver;
    struct gb_epoch_allocator *epochs;
    struct gb_preparer_limits lookup;
    uint64_t attempt_delay_ns;
};
struct gb_dial;
struct gb_dial_result {
    struct gb_stream *stream;          /* Owned, connected, with its CONNECT result delivered. */
    struct gb_stream_result connected; /* Caller acknowledges on the returned stream. */
    struct gb_peer peer; /* Owned independently of stream and dialer; fd=-1 on failure. */
};
struct gb_dial_status {
    size_t allocation, reserved;
    uint64_t wake_at; /* 0 runnable, UINT64_MAX idle, otherwise absolute monotonic. */
    int retry_error;
    bool ready, closed;
};
int gb_dial_initial_reservation(enum gb_dial_kind kind, const struct gb_dial_options *options,
                                size_t *bytes);
/* Name/executable/epoch storage is borrowed through destruction. Path directory
 * and peer descriptors are privately duplicated during start. Partial admission
 * can return a non-null owner on error: stop, progress, take result, destroy.
 * A budget reserves one eventual receive buffer and one attempt; additional
 * concurrent attempts consume only their control storage until selection. */
int gb_dial_start(struct gb_dial **out, struct gb_reactor *reactor,
                  const struct gb_dial_target *target, const struct gb_dial_options *options,
                  size_t allocation_limit);
int gb_dial_observe(struct gb_dial *dial, void (*notify)(void *), void *context);
int gb_dial_progress(struct gb_dial *dial, size_t allocation_limit);
int gb_dial_next(struct gb_dial *dial, struct gb_dial_result *result);
int gb_dial_status(const struct gb_dial *dial, struct gb_dial_status *status);
/* A winner already transferred to the caller is unaffected. Before transfer,
 * stop replaces an untaken winner with a terminal failure after retirement. */
int gb_dial_stop(struct gb_dial *dial, int reason);
int gb_dial_destroy(struct gb_dial **dial);
#endif
