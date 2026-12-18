#ifndef GAYBAR_CONFIG_ACTIONS_H
#define GAYBAR_CONFIG_ACTIONS_H
#include "model/binding_program.h"
#include "protocol/popup.h"

struct gb_declarations;
struct gb_decl_model_source;
enum gb_action_trigger : uint32_t {
    GB_TRIGGER_CLICK,
    GB_TRIGGER_PRESS,
    GB_TRIGGER_RELEASE,
    GB_TRIGGER_AXIS,
    GB_TRIGGER_WHEEL,
    GB_TRIGGER_ENTER,
    GB_TRIGGER_LEAVE,
    GB_TRIGGER_MOTION,
    GB_TRIGGER_KEY,
    GB_TRIGGER_RESIZE,
    GB_TRIGGER_COMPANION,
    GB_TRIGGER_TEXT_COMMIT
};
enum gb_action_event_field : uint32_t {
    GB_EVENT_SURFACE_X,
    GB_EVENT_SURFACE_Y,
    GB_EVENT_X,
    GB_EVENT_Y,
    GB_EVENT_WIDTH,
    GB_EVENT_HEIGHT,
    GB_EVENT_NORMALIZED_X,
    GB_EVENT_NORMALIZED_Y,
    GB_EVENT_BUTTON,
    GB_EVENT_STATE,
    GB_EVENT_AXIS,
    GB_EVENT_VALUE,
    GB_EVENT_TIME_MS,
    GB_EVENT_SERIAL,
    GB_EVENT_SEAT,
    GB_EVENT_RECEIVED_NS,
    GB_EVENT_KEYCODE,
    GB_EVENT_KEYSYM,
    GB_EVENT_MODIFIERS,
    GB_EVENT_CONSUMED,
    GB_EVENT_BASE_CODEPOINT,
    GB_EVENT_COMPOSING,
    GB_EVENT_TEXT,
    GB_EVENT_ACTIVATION_TOKEN,
    GB_EVENT_SCREEN_X,
    GB_EVENT_SCREEN_Y,
    GB_EVENT_COLUMNS,
    GB_EVENT_ROWS,
    GB_EVENT_FIELDS
};
enum gb_argument_kind : uint32_t {
    GB_ARGUMENT_LITERAL,
    GB_ARGUMENT_CELL,
    GB_ARGUMENT_EVENT,
    GB_ARGUMENT_TABLE,
    GB_ARGUMENT_ARRAY
};
enum : uint32_t { GB_ARGUMENT_SOURCE_BITS = 28, GB_ARGUMENT_SOURCE_MASK = (1u << 28) - 1 };
/* A source is a GBC node identity, hence bounded by the u32 image extent. */
static_assert((UINT32_MAX - 32) / 24 < (1u << GB_ARGUMENT_SOURCE_BITS));
static_assert(GB_EVENT_FIELDS < 31);
/* Prepared sibling-contiguous order. source_kind preserves the original key
 * and diagnostic node. Literal: a is the value node (possibly inside @literal).
 * Cell/event: a is its prepared operand, b the next dynamic node or UINT32_MAX.
 * Container: a/b are first child/count.
 * No pointers, per-node allocations, traversal links or later shape discovery. */
struct gb_argument_node {
    uint32_t source_kind, a, b;
};
static_assert(sizeof(struct gb_argument_node) == 12);
static inline enum gb_argument_kind gb_argument_kind(const struct gb_argument_node *node)
{
    return (enum gb_argument_kind)(node->source_kind >> GB_ARGUMENT_SOURCE_BITS);
}
static inline uint32_t gb_argument_source(const struct gb_argument_node *node)
{
    return node->source_kind & GB_ARGUMENT_SOURCE_MASK;
}
enum : uint32_t {
    GB_ACTION_WHEN_PRESENT = 1u << 0,
    GB_ACTION_WHEN_NEGATE = 1u << 1,
    GB_ACTION_CLOSE_POPUP_ALWAYS = 1u << 2,
    GB_ACTION_CLOSE_POPUP_CELL = 1u << 3,
    GB_ACTION_CLOSE_POPUP_NEGATE = 1u << 4,
    GB_ACTION_OPEN_WHILE_NEGATE = 1u << 5,
    GB_ACTION_READY_WHEN_NEGATE = 1u << 6
};
struct gb_decl_action_group {
    uint32_t source, first, count;
};
struct gb_decl_action {
    uint32_t source, provider;
    uint32_t next_candidate, action_flags, when_ref;
    union {
        struct {
            uint32_t name, arguments, count, plan;
        };
        struct {
            uint32_t popup_width, popup_height, popup_rules, popup_time_low;
        };
    };
    enum gb_action_trigger trigger;
    union {
        uint32_t code;    /* UINT32_MAX means any button/axis/key. */
        uint32_t purpose; /* Application content purpose for a text-commit binding. */
    };
    union {
        struct {
            uint32_t key_bytes, text_bytes, dynamic, close_cell, reserved[3];
        };
        struct {
            int32_t popup_x, popup_y;
            uint32_t popup_time_high, popup_on_open, popup_on_close, popup_open_while,
                popup_ready_when;
        };
    };
};
static constexpr uint32_t GB_ACTION_POPUP = UINT32_C(1) << 31;
static constexpr uint32_t GB_ACTION_POPUP_RESIZABLE = GB_POPUP_RESIZABLE;
static inline bool gb_action_is_popup(const struct gb_decl_action *a)
{
    return (a->provider & GB_ACTION_POPUP) != 0;
}
static inline struct gb_popup_policy gb_action_popup_policy(const struct gb_decl_action *a)
{
    return (struct gb_popup_policy){
        a->popup_width, a->popup_height, a->popup_rules,
        a->popup_x,     a->popup_y,      ((uint64_t)a->popup_time_high << 32) | a->popup_time_low};
}
static_assert(sizeof(struct gb_decl_action_group) == 12 && sizeof(struct gb_decl_action) == 72);
static inline uint32_t gb_action_selector(const struct gb_decl_action *a)
{
    return (a->trigger == GB_TRIGGER_RESIZE || a->trigger == GB_TRIGGER_TEXT_COMMIT) ? UINT32_MAX
                                                                                     : a->code;
}
struct gb_decl_action_program {
    const struct gb_argument_node *nodes;
    uint32_t count, events, key_bytes, text_bytes, dynamic;
    struct gb_binding_program bindings; /* Cells/sources only; no text-format parts. */
    const struct gb_decl_model_source *sources;
    uint64_t activation_timeout_ns; /* Zero allows an unlimited wait. */
};
const struct gb_decl_action_group *gb_declarations_action_group(const struct gb_declarations *d,
                                                                uint32_t group);
const struct gb_decl_action *gb_declarations_action(const struct gb_declarations *d,
                                                    uint32_t action);
uint32_t gb_declarations_action_count(const struct gb_declarations *d);
int gb_declarations_action_program(const struct gb_declarations *d, uint32_t action,
                                   struct gb_decl_action_program *program);
#endif
