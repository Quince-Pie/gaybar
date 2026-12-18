#ifndef GAYBAR_PROVIDERS_TRAY_ROSTER_H
#define GAYBAR_PROVIDERS_TRAY_ROSTER_H
#include "protocol/value.h"
#include <stddef.h>

struct gb_tray_roster_node;
struct gb_tray_roster_index;
struct gb_tray_roster {
    struct gb_tray_roster_node *nodes;
    struct gb_tray_roster_index *index;
    uint64_t *order_ids;
    uint32_t *order_slots;
    uint32_t used, free_head;
    size_t budget, allocation, peak;
    uint64_t next_id, revision;
    uint32_t count, capacity;
};
struct gb_tray_item_view {
    uint64_t id;
    struct gb_bytes key, service, path, owner;
};
struct gb_tray_roster_cursor {
    uint64_t revision;
    uint32_t position;
};
/* Inputs are semantically validated bus names/object paths. key is the exact
 * service+path registration; path starts at service_bytes. A name-only key is
 * used by the separate host registry. Views borrow storage
 * until the next mutation. Names fit the protocol's 255-byte name limit; paths
 * have no additional convenience limit. The allocation budget includes object,
 * capacities, all variable strings and simultaneous old/new growth storage. */
int gb_tray_roster_init(struct gb_tray_roster *roster, size_t allocation_bytes);
/* 0 retains an identical registration, 1 inserts, 2 replaces its owner. Each
 * owner replacement gets a new ID. Failure preserves rows, IDs and revision.
 * retired_id identifies the replaced row; no ID is ever reused by clear. */
int gb_tray_roster_put(struct gb_tray_roster *roster, struct gb_bytes key, uint32_t service_bytes,
                       struct gb_bytes owner, uint64_t *id, uint64_t *retired_id);
int gb_tray_roster_key(const struct gb_tray_roster *roster, struct gb_bytes key,
                       struct gb_tray_item_view *out);
int gb_tray_roster_id(const struct gb_tray_roster *roster, uint64_t id,
                      struct gb_tray_item_view *out);
/* 1 removes the exact ID; stale IDs return 0 and cannot remove its replacement. */
int gb_tray_roster_remove(struct gb_tray_roster *roster, uint64_t id);
/* Each callback borrows the retiring view and must not otherwise access the roster.
 * A nonempty service restricts retirement to that service AND exact old owner;
 * an empty service selects every registration of the exact unique owner.
 * All matching rows retire even if a notification callback fails. The first
 * callback error is returned after normalization; unrelated rows remain intact. */
int gb_tray_roster_retire(struct gb_tray_roster *roster, struct gb_bytes service,
                          struct gb_bytes owner,
                          int (*notify)(void *, const struct gb_tray_item_view *), void *context,
                          uint32_t *removed);
/* Starts with a zero cursor; returns IDs in increasing order. A mutation makes
 * an existing cursor ESTALE, so partially constructed models cannot mix views. */
int gb_tray_roster_next(const struct gb_tray_roster *roster, struct gb_tray_roster_cursor *cursor,
                        struct gb_tray_item_view *out);
/* Exact bytes for one service, path and owner text column per row. Consumers
 * allocate their complete model before one ordered write pass. */
size_t gb_tray_roster_text_bytes(const struct gb_tray_roster *roster);
int gb_tray_roster_clear(struct gb_tray_roster *roster);
/* Several role-specific collections may publish the same model. Carry the
 * highest prior ID across their handoffs without reusing an identity. */
void gb_tray_roster_ids_after(struct gb_tray_roster *roster, uint64_t last);
void gb_tray_roster_release(struct gb_tray_roster *roster);
#endif
