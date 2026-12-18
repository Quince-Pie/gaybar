#ifndef GAYBAR_PROVIDERS_TRAY_OPTIONS_H
#define GAYBAR_PROVIDERS_TRAY_OPTIONS_H
#include <stddef.h>
#include <stdint.h>
enum tray_sort_mode : uint8_t {
    TRAY_SORT_REGISTRATION = 0,
    TRAY_SORT_STATUS = 1,
    TRAY_SORT_CATEGORY = 2,
    TRAY_SORT_ID = 3
};
struct tray_options {
    size_t bus_bytes, calls_bytes, outbox_bytes, owner_bytes, registry_bytes, hosts_bytes,
        pending_bytes, items_bytes, item_bytes, image_meta_bytes, menu_bytes;
    uint32_t message_bytes, decode_bytes, outgoing_bytes, auth_bytes, owner_meta_bytes,
        owner_rpc_bytes, snapshot_bytes, work, byte_work, pending_actions;
    uint64_t timeout, retry, retry_min;
    uint16_t icon_size, icon_scale;
    uint8_t icon_theme_len, pinned_count;
    enum tray_sort_mode sort;
    bool show_passive;
    char icon_theme[128];
    uint8_t pinned_len[16];
    char pinned[16][64];
};
#endif
