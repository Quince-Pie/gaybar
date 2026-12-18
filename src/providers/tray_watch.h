#ifndef GAYBAR_PROVIDERS_TRAY_WATCH_H
#define GAYBAR_PROVIDERS_TRAY_WATCH_H
#include "module/bus_message.h"

enum gb_tray_control_kind : uint8_t {
    GB_TRAY_HELLO,
    GB_TRAY_MATCH_OWNERS,
    GB_TRAY_MATCH_WATCHER,
    GB_TRAY_MACHINE,
    GB_TRAY_HOST_NAME,
    GB_TRAY_LOOKUP_WATCHER,
    GB_TRAY_CLAIM_WATCHER,
    GB_TRAY_REGISTER_HOST,
    GB_TRAY_LIST_ITEMS,
    GB_TRAY_CONTROL_COUNT
};
enum gb_tray_role : uint8_t { GB_TRAY_STARTING, GB_TRAY_WAITING, GB_TRAY_HOST, GB_TRAY_WATCHER };
struct gb_tray_name {
    char bytes[256];
    uint32_t length;
};
struct gb_tray_watch {
    struct gb_tray_name unique, owner;
    char host[96], machine[32];
    uint64_t tickets[GB_TRAY_CONTROL_COUNT], scopes[GB_TRAY_CONTROL_COUNT];
    uint64_t next_ticket, revision, owner_generation, host_nonce;
    uint32_t host_length;
    uint16_t done;
    enum gb_tray_role role;
    bool owner_known, claim_denied;
};
struct gb_tray_control {
    struct gb_bus_message_spec message;
    struct gb_bus_body body;
    uint64_t ticket;
    enum gb_tray_control_kind kind;
};
/* One connection owns this reconciliation state. Strings in commands borrow it
 * until the next mutation. Encode immediately, retaining ticket for revalidation
 * before first offer and reply handling. Independent startup calls may pipeline. */
void gb_tray_watch_init(struct gb_tray_watch *watch);
int gb_tray_watch_next(struct gb_tray_watch *watch, struct gb_tray_control *out);
/* 1 validates the pending command's current scope and returns its unique/bus
 * sender. 0 means absent/stale; finish still retires a stale pending ticket. */
int gb_tray_watch_current(const struct gb_tray_watch *watch, uint64_t ticket,
                          struct gb_bytes *sender);
/* The resolver observed that a lookup answer's unique owner already died.
 * Retire that exact lookup ticket and request fresh information. */
int gb_tray_watch_retry_lookup(struct gb_tray_watch *watch, uint64_t ticket);
/* Request another item snapshot after the current one has retired. */
void gb_tray_watch_refresh(struct gb_tray_watch *watch);
int gb_tray_watch_retry_items(struct gb_tray_watch *watch, uint64_t ticket);
/* The caller has applied a complete value from this exact watcher authority.
 * It must cancel any old item-list RPC when this retires that control ticket. */
int gb_tray_watch_items_observed(struct gb_tray_watch *watch, uint64_t authority);
/* Caller has validated reply kind, sender, destination, and typed body. text is
 * a decoded Hello/owner/machine string; number is RequestName's reply. LIST_ITEMS
 * completes only after the caller has consumed its validated array. Unique-name
 * strings must already be validated by the wire adapter. Returns 1 on watcher
 * authority change, 0 otherwise; negative errors require connection recovery. */
int gb_tray_watch_finish(struct gb_tray_watch *watch, uint64_t ticket, struct gb_bytes error,
                         struct gb_bytes text, uint32_t number);
/* A validated NameOwnerChanged from the bus. Returns 1 for watcher authority
 * changes, which invalidate the caller's item/property state, otherwise 0. */
int gb_tray_watch_owner(struct gb_tray_watch *watch, struct gb_bytes name,
                        struct gb_bytes old_owner, struct gb_bytes new_owner);
#endif
