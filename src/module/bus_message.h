#ifndef GAYBAR_MODULE_BUS_MESSAGE_H
#define GAYBAR_MODULE_BUS_MESSAGE_H
#include "bus_wire.h"

/* Typed shapes used by the bus/watcher protocol. No generic native object graph
 * or ambient IO is exposed. New protocol bodies get explicit typed adapters. */
enum gb_bus_body_kind : uint32_t {
    GB_BUS_BODY_EMPTY,
    GB_BUS_BODY_STRING,
    GB_BUS_BODY_SS,
    GB_BUS_BODY_SSS,
    GB_BUS_BODY_U32,
    GB_BUS_BODY_I32,
    GB_BUS_BODY_BOOL,
    GB_BUS_BODY_SU,
    GB_BUS_BODY_STRINGS,
    GB_BUS_BODY_V_STRINGS,
    GB_BUS_BODY_V_I32,
    GB_BUS_BODY_V_BOOL,
    GB_BUS_BODY_WATCHER,
    GB_BUS_BODY_WATCHER_CHANGED,
    GB_BUS_BODY_WATCHER_INVALIDATED,
    GB_BUS_BODY_EMPTY_DICT,
    GB_BUS_BODY_SSV,
    GB_BUS_BODY_HOST_CHANGED,
    GB_BUS_BODY_IS,
    GB_BUS_BODY_II,
    GB_BUS_BODY_MENU_GET_LAYOUT,
    GB_BUS_BODY_MENU_GET_GROUP,
    GB_BUS_BODY_MENU_IDS,
    GB_BUS_BODY_MENU_EVENT,
    GB_BUS_BODY_MENU_EVENT_GROUP
};
struct gb_bus_strings {
    const struct gb_bytes *data;
    uint32_t count, host;
};
struct gb_bus_menu_layout_args {
    int32_t parent_id, recursion_depth;
    struct gb_bus_strings properties;
};
struct gb_bus_menu_group_args {
    const int32_t *ids;
    uint32_t id_count;
    struct gb_bus_strings properties;
};
struct gb_bus_menu_event {
    int32_t id;
    struct gb_bytes event_id;
    struct gb_bytes data_text;
    int32_t data_i32;
    uint32_t timestamp;
    uint8_t data_is_i32;
};
struct gb_bus_menu_events {
    const struct gb_bus_menu_event *events;
    uint32_t count;
};
struct gb_bus_body {
    enum gb_bus_body_kind kind;
    union {
        struct gb_bytes texts[3];
        uint32_t number;
        int32_t numbers[2];
        struct {
            struct gb_bytes text;
            uint32_t number;
        } su;
        struct {
            int32_t number;
            struct gb_bytes text;
        } is;
        struct gb_bus_strings strings;
        struct gb_bus_menu_layout_args menu_layout;
        struct gb_bus_menu_group_args menu_group;
        struct gb_bus_menu_event menu_event;
        struct gb_bus_menu_events menu_events;
    } value;
};
struct gb_bus_message_spec {
    struct gb_bytes path, interface, member, error, destination;
    uint32_t serial, reply;
    uint8_t kind, flags;
    bool big_endian;
};
struct gb_bus_message {
    uint8_t *data;
    uint32_t length, capacity;
};
/* Inputs are immutable borrows for this call. Initialize descriptors with {}.
 * out must be empty; ownership transfers only on success. maximum is a caller
 * message-byte bound, additionally bounded by the D-Bus message limit. */
int gb_bus_message_encode(const struct gb_bus_message_spec *spec, const struct gb_bus_body *body,
                          uint32_t maximum, struct gb_bus_message *out);
void gb_bus_message_release(struct gb_bus_message *message);
struct gb_bus_body_view {
    struct gb_bus_span texts[3];
    uint32_t number;
    struct gb_bus_span *array;
    uint32_t count, capacity;
};
/* Extends the packet/header loan with an exact typed body. Array metadata alone
 * is owned; spans still borrow the packet. allocation_bytes bounds metadata,
 * including simultaneous old/new buffers while growing. Failure preserves out.
 * Release a prior owned array before reuse. EMPTY through V_BOOL, WATCHER_CHANGED and SSV
 * decode. SSV validates/skips the read-only Set value and exports its two names. */
int gb_bus_body_read(const struct gb_bus_packet *packet, const struct gb_bus_header *header,
                     enum gb_bus_body_kind kind, uint32_t allocation_bytes,
                     struct gb_bus_body_view *out);
void gb_bus_body_release(struct gb_bus_body_view *view);
enum gb_bus_name_kind : uint32_t { GB_BUS_NAME_BUS, GB_BUS_NAME_UNIQUE, GB_BUS_NAME_PATH };
enum : uint32_t {
    GB_BUS_WATCHER_ITEMS_PRESENT = 1,
    GB_BUS_WATCHER_ITEMS_USABLE = 2,
    GB_BUS_WATCHER_ITEMS_INVALIDATED = 4,
    GB_BUS_WATCHER_ITEMS_DUPLICATE = 8,
    GB_BUS_WATCHER_ITEMS_BAD_TYPE = 16
};
/* Reading WATCHER_CHANGED exports its interface in texts[0], the item list in
 * array, and the above flags in number. Other properties remain validated but
 * uninterpreted. Invalidation/duplicates clear USABLE; malformed wire is atomic. */
int gb_bus_name_validate(const struct gb_bytes *value, enum gb_bus_name_kind kind);
#endif
