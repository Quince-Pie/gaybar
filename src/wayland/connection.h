#ifndef GAYBAR_WAYLAND_CONNECTION_H
#define GAYBAR_WAYLAND_CONNECTION_H

#include "reactor/dispatch.h"
#include <wayland-client-core.h>

struct gb_wayland;
struct gb_wayland_error {
    int error;
    uint32_t protocol_code, object_id;
    const char *interface;
};
struct gb_wayland_stats {
    uint64_t prepared, read, cancelled, dispatched, flushes, write_waits;
    uint32_t output_credit;
    bool reading, stopping, write_blocked;
};

/* Takes display ownership only on success; all its proxies use the default
 * queue on this sole owner thread. No other thread/library may read/dispatch
 * this display. The reactor duplicates its FD and only observes readiness.
 * Use a fresh display; io_bytes is an explicit power-of-two buffer quota from
 * 64 KiB (the complete Wayland wire-message range) through 1 GiB. Frontends must
 * bound queued marshalling while writable credit is absent. */
[[nodiscard]] int gb_wayland_attach(struct gb_wayland **out, struct gb_reactor *reactor,
                                    uint64_t owner, struct wl_display *display, uint32_t io_bytes);
struct wl_display *gb_wayland_display(struct gb_wayland *connection);
/* All native marshalling producers reserve their wire bytes (plus four bytes
 * per transferred FD) first. Credit returns only after a complete flush. This
 * is admission, not a security boundary for native callers with display access. */
[[nodiscard]] int gb_wayland_reserve_output(struct gb_wayland *connection, uint32_t bytes);

/* Before every reactor wait: dispatch at most callback_budget application
 * events, flush, and prepare a read. Returns 0 when this connection may wait, 1 when
 * local work remains (use a nonblocking reactor turn), or negative errno.
 * The caller must also check its own work produced by callbacks before waiting.
 * Call finish after routing the wait's CQEs, including empty/error turns.
 * No callbacks run between a successful prepare and its read/cancel pair. */
[[nodiscard]] int gb_wayland_begin(struct gb_wayland *connection, uint32_t callback_budget);
/* Split form for clients that derive outgoing requests from dispatched events.
 * Finish all such producers before prepare flushes the display for this wait. */
[[nodiscard]] int gb_wayland_dispatch_pending(struct gb_wayland *connection,
                                              uint32_t callback_budget);
[[nodiscard]] int gb_wayland_prepare(struct gb_wayland *connection);
[[nodiscard]] int gb_wayland_finish(struct gb_wayland *connection);
/* Stop cancels a prepared read and both native readiness watches. On admission
 * pressure, retain the connection, route events, and retry stop. */
[[nodiscard]] int gb_wayland_stop(struct gb_wayland *connection);
[[nodiscard]] int gb_wayland_get_error(const struct gb_wayland *connection,
                                       struct gb_wayland_error *error);
[[nodiscard]] int gb_wayland_get_stats(const struct gb_wayland *connection,
                                       struct gb_wayland_stats *stats);
/* Caller destroys application proxies first. Refuses live target/control
 * leases; then disconnects display and consumes the handle even on close error. */
[[nodiscard]] int gb_wayland_destroy(struct gb_wayland **connection);
#endif
