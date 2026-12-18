#ifndef GAYBAR_TRAY_ACTION_TYPES_H
#define GAYBAR_TRAY_ACTION_TYPES_H
/* The call registry owns serials, offer order and deadlines. These slots
 * retain only the facts needed to perform one action and return its result. */
enum tray_action_method { TRAY_SCROLL, TRAY_ACTIVATE, TRAY_SECONDARY, TRAY_CONTEXT };
struct tray_token {
    uint32_t length;
    uint8_t text[];
};
struct tray_action_request {
    uint64_t registration;
    struct tray_token *token;
    union {
        struct {
            int32_t delta;
            uint32_t axis;
        };
        int32_t coords[2];
    };
};
struct tray_action_owner {
    uint8_t length;
    union {
        uint8_t name[16];
        uint8_t *long_name;
    };
};
struct tray_action_slot {
    uint64_t operation;
    union {
        struct tray_action_request request;
        struct tray_action_owner owner;
        struct {
            struct gb_action_result result;
            uint32_t next;
        };
    };
};
struct tray_actions {
    struct tray_action_slot *slots;
    uint32_t used, capacity, free_head, done_head, done_tail;
};
#endif
