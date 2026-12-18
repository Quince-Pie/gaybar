#ifndef GAYBAR_PROVIDERS_TRAY_HOST_H
#define GAYBAR_PROVIDERS_TRAY_HOST_H
#include "module/bus_wire.h"
#include "tray_roster.h"

struct gb_tray_host_node;
struct gb_tray_host_index;
struct gb_tray_host {
    struct gb_tray_host_node *nodes;
    struct gb_tray_host_index *index;
    uint64_t *order_ids;
    uint32_t *order_slots;
    size_t budget, allocation, peak, text_bytes;
    uint64_t next_id, revision, generation, authority, snapshot;
    uint32_t count, wanted, ready, capacity, used, free_head;
    bool needs_snapshot, snapshot_obsolete, has_confirmed;
    /* Retirement runs before key storage is reclaimed. It must not reenter
     * this collection. It cancels pending owner/property work for this ID. */
    void (*retire)(void *context, uint64_t id);
    void *context;
};
struct gb_tray_host_report {
    uint32_t accepted, duplicates, invalid, first_invalid;
};
/* One invocation thread owns this collection. It stores a key only once,
 * whether unresolved, resolved, or temporarily retained as a tombstone.
 * The budget includes all capacities, payloads, staging and growth overlap. */
int gb_tray_host_init(struct gb_tray_host *host, size_t allocation_bytes,
                      void (*retire)(void *, uint64_t), void *context);
/* A different watcher authority retires every old registration. Zero authority
 * disables external-watcher membership. IDs survive resets without reuse. */
int gb_tray_host_sync(struct gb_tray_host *host, uint64_t generation, uint64_t authority);
/* The caller already qualified sender, interface, path and current watcher
 * authority. Keys use the current KDE service+object-path representation.
 * Invalid keys return EINVAL; no name-only compatibility interpretation exists.
 * A resource failure invalidates the pending snapshot and sets needs_snapshot,
 * so failure to retain a newer delta cannot let an older reply win. */
int gb_tray_host_delta(struct gb_tray_host *host, uint64_t generation, uint64_t authority,
                       bool registered, struct gb_bytes key);
/* One outstanding snapshot. Deltas since begin override its entries and
 * omissions. Tombstones keep removals authoritative until finish/abort.
 * The nonzero token must not be reused within a connection generation. */
int gb_tray_host_begin(struct gb_tray_host *host, uint64_t token);
/* Spans borrow a validated string-array body. New keys are prepared privately;
 * allocation failure preserves membership, retained capacity and the pending
 * snapshot (peak accounting may increase). Invalid entries are omitted and
 * reported by original array index. Such an incomplete list cannot establish
 * absence of unmentioned known rows: they survive and needs_snapshot is set.
 * Explicit newer removals still win. A wrong
 * generation/token returns 0, success returns 1. The report commits on success.
 * Previously resolved survivors keep their IDs and owner/property authority. */
int gb_tray_host_snapshot(struct gb_tray_host *host, uint64_t generation, uint64_t token,
                          struct gb_bytes source, const struct gb_bus_span *keys, uint32_t count,
                          struct gb_tray_host_report *report);
/* A newer complete value carried by PropertiesChanged supersedes the pending
 * method snapshot. Its earlier fence/tombstones retire even if allocation fails;
 * failure preserves current membership and requests a fresh snapshot. */
int gb_tray_host_replace(struct gb_tray_host *host, uint64_t generation, uint64_t authority,
                         struct gb_bytes source, const struct gb_bus_span *keys, uint32_t count,
                         struct gb_tray_host_report *report);
int gb_tray_host_abort(struct gb_tray_host *host, uint64_t generation, uint64_t token);
void gb_tray_host_invalidate(struct gb_tray_host *host);
/* The owner resolver must additionally establish a current service/unique-owner
 * lease before bind. A retired membership ID cannot bind its replacement.
 * End borrowed lookup arguments before bind, which may replace key storage.
 * Binding an unresolved ID publishes it without changing identity. Rebinding a
 * resolved ID to a different owner is rejected; retire the exact old owner first. */
int gb_tray_host_bind(struct gb_tray_host *host, uint64_t id, struct gb_bytes owner);
int gb_tray_host_owner_lost(struct gb_tray_host *host, struct gb_bytes name,
                            struct gb_bytes old_owner);
/* Current desired rows may have an empty owner. resolved_only skips them.
 * Cursors have the same revision/ID ordering contract as the watcher roster. */
int gb_tray_host_id(const struct gb_tray_host *host, uint64_t id, bool resolved_only,
                    struct gb_tray_item_view *out);
/* A retained display row can survive an incomplete list. Actions require a
 * positive membership observation and the exact resolved unique owner. */
int gb_tray_host_action_id(const struct gb_tray_host *host, uint64_t id,
                           struct gb_tray_item_view *out);
int gb_tray_host_next(const struct gb_tray_host *host, struct gb_tray_roster_cursor *cursor,
                      bool resolved_only, struct gb_tray_item_view *out);
/* Exact removal also supports a qualified NameHasNoOwner resolver completion. */
int gb_tray_host_remove(struct gb_tray_host *host, uint64_t id);
void gb_tray_host_ids_after(struct gb_tray_host *host, uint64_t last);
void gb_tray_host_release(struct gb_tray_host *host);
#endif
