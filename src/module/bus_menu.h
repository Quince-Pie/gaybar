#ifndef GAYBAR_MODULE_BUS_MENU_H
#define GAYBAR_MODULE_BUS_MENU_H
#include "bus_wire.h"

/* Iterative, zero-recursion com.canonical.dbusmenu wire decoder.
 * Spans borrow packet->bytes for the current call; metadata arrays are bounded
 * by allocation_bytes and released by gb_bus_menu_release. */
enum gb_bus_menu_kind : uint32_t {
    GB_BUS_MENU_LAYOUT,               /* u(ia{sv}av) */
    GB_BUS_MENU_GROUP_PROPERTIES,     /* a(ia{sv}) */
    GB_BUS_MENU_PROPERTIES_UPDATED,   /* a(ia{sv})a(ias) */
    GB_BUS_MENU_LAYOUT_UPDATED,       /* ui */
    GB_BUS_MENU_ACTIVATION_REQUESTED, /* iu */
    GB_BUS_MENU_ABOUT_TO_SHOW_GROUP   /* ai */
};

enum : uint16_t {
    GB_MENU_PROP_TYPE = 1u << 0,
    GB_MENU_PROP_LABEL = 1u << 1,
    GB_MENU_PROP_ENABLED = 1u << 2,
    GB_MENU_PROP_VISIBLE = 1u << 3,
    GB_MENU_PROP_ICON_NAME = 1u << 4,
    GB_MENU_PROP_ICON_DATA = 1u << 5,
    GB_MENU_PROP_SHORTCUT = 1u << 6,
    GB_MENU_PROP_TOGGLE_TYPE = 1u << 7,
    GB_MENU_PROP_TOGGLE_STATE = 1u << 8,
    GB_MENU_PROP_CHILDREN_DISPLAY = 1u << 9,
    GB_MENU_PROP_DISPOSITION = 1u << 10
};

enum : uint16_t {
    GB_MENU_ISSUE_DUPLICATE_PROP = 1u << 0,
    GB_MENU_ISSUE_BAD_PROP_TYPE = 1u << 1,
    GB_MENU_ISSUE_BAD_CHILD_VARIANT = 1u << 2,
    GB_MENU_ISSUE_DEPTH_CLAMPED = 1u << 3
};

struct gb_bus_menu_node {
    int32_t id;
    uint32_t parent;
    uint16_t depth;
    uint16_t present;
    uint16_t usable;
    uint16_t issues;
    int32_t toggle_state;
    bool enabled;
    bool visible;
    uint8_t pad[2];
    struct gb_bus_span kind_text;
    struct gb_bus_span label;
    struct gb_bus_span icon_name;
    struct gb_bus_span icon_data;
    struct gb_bus_span toggle_type;
    struct gb_bus_span children_display;
    struct gb_bus_span disposition;
    uint32_t shortcut_first;
    uint32_t shortcut_count;
};

struct gb_bus_menu_removed {
    int32_t id;
    uint16_t mask;
    uint16_t issues;
};

struct gb_bus_menu_view {
    uint32_t revision;
    int32_t item_id;
    uint32_t timestamp;
    uint32_t issues;
    struct gb_bus_menu_node *nodes;
    uint32_t node_count, node_capacity;
    struct gb_bus_span *shortcuts;
    uint32_t shortcut_count, shortcut_capacity;
    struct gb_bus_menu_removed *removed;
    uint32_t removed_count, removed_capacity;
    int32_t *ids;
    uint32_t id_count, id_capacity;
};

int gb_bus_menu_read(const struct gb_bus_packet *packet, const struct gb_bus_header *header,
                     enum gb_bus_menu_kind kind, uint32_t allocation_bytes,
                     struct gb_bus_menu_view *out);
void gb_bus_menu_release(struct gb_bus_menu_view *view);
#endif
