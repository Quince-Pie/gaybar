#ifndef GAYBAR_PROVIDERS_TRAY_MENU_TYPES_H
#define GAYBAR_PROVIDERS_TRAY_MENU_TYPES_H
#include "module/bus_message.h"
#include "tray_menu_store.h"

static constexpr uint64_t MENU_TAG = UINT64_C(1) << 61;
enum { TRAY_MENU_MAX_RPCS = 12 };

enum tray_menu_rpc_kind : uint8_t {
    MENU_RPC_NONE,
    MENU_RPC_ADD_MATCH,
    MENU_RPC_REMOVE_MATCH,
    MENU_RPC_ABOUT_TO_SHOW,
    MENU_RPC_OPEN_LAYOUT,
    MENU_RPC_GET_LAYOUT,
    MENU_RPC_ABOUT_TO_SHOW_GROUP,
    MENU_RPC_GET_GROUP_PROPS,
    MENU_RPC_EVENT,
    MENU_RPC_EVENT_GROUP
};

struct tray_menu_rpc {
    struct gb_bus_message message;
    uint64_t session;
    uint32_t serial;
    uint32_t action_slot; /* UINT32_MAX when internal/signal-driven */
    uint32_t expected_revision;
    int32_t target_id;
    enum tray_menu_rpc_kind kind;
    bool check_revision;
    bool close_after;
};

struct tray_token;

struct tray_menu_state {
    struct gb_tray_menu_store store;
    uint64_t session, next_session;
    uint64_t registration, connection, watcher_authority;
    uint8_t owner[256];
    uint8_t owner_len;
    char *path;
    uint32_t path_len, path_cap;
    char *match_rule;
    uint32_t match_rule_len, match_rule_cap;
    struct tray_token *open_token;
    int32_t open_coords[2];
    uint32_t open_timestamp;
    uint8_t *label_scratch;
    uint32_t label_scratch_cap;
    int32_t activation_id;
    uint32_t activation_timestamp;
    int error;
    bool open, loading, has_layout, layout_stale, match_active, ever_published, changed;
    struct tray_menu_rpc rpcs[TRAY_MENU_MAX_RPCS];
};
#endif
