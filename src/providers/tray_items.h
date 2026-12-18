#ifndef GAYBAR_PROVIDERS_TRAY_ITEMS_H
#define GAYBAR_PROVIDERS_TRAY_ITEMS_H
#include "module/bus_message.h"
#include "tray_state.h"

struct tray_icon_task;
struct gb_tray_item {
    uint64_t id, generation, deadline, retry;
    struct gb_tray_state state;
    union {
        struct gb_bus_message message; /* state.pending != 0 */
        struct {
            uint32_t heap, next;
        } waiting;
    };
    int error;
    struct tray_icon_task *icons[GB_TRAY_ICON_FAMILIES];
    int image_error;
    uint8_t image_retry;
    uint8_t query_missed;
    bool menu_unsupported;
};
struct gb_tray_items_index;
struct gb_tray_items {
    struct gb_tray_item *items;
    struct gb_tray_items_index *index;
    uint64_t *deadlines;
    uint32_t *heap;
    size_t budget, item_budget, allocation, peak;
    uint64_t text_bytes; /* Exact currently usable text payload for the model. */
    uint32_t capacity, count, free_head, heap_count;
    /* Must not access this store. Called before retiring the exact wire call. */
    void (*cancel)(void *context, uint64_t generation, uint32_t serial);
    void *context;
    /* Owner-thread hook after successful property replacement, or before exact
     * slot retirement. touched includes refreshed physical storage even when
     * the projected valid pixel family compares equal. */
    void (*images)(void *context, uint32_t slot, uint8_t touched, uint8_t changed, bool removing);
};
/* The shared limit covers all records/index/heap capacities, retained encoded
 * messages, property storage and simultaneous property/growth staging. Codec
 * construction temporaries and transport/SDK storage have separate limits. */
int gb_tray_items_init(struct gb_tray_items *items, size_t shared_bytes, size_t item_bytes,
                       void (*cancel)(void *, uint64_t, uint32_t), void *context);
int gb_tray_items_add(struct gb_tray_items *items, uint64_t id, uint64_t generation,
                      uint32_t *slot);
int gb_tray_items_find(const struct gb_tray_items *items, uint64_t id, uint32_t *slot);
struct gb_tray_item *gb_tray_items_at(struct gb_tray_items *items, uint32_t slot);
/* Entries are stable by index, not address. Borrows expire on metadata growth. */
int gb_tray_items_remove(struct gb_tray_items *items, uint64_t id);
int gb_tray_items_due(const struct gb_tray_items *items, uint64_t now, uint32_t *slot);
uint64_t gb_tray_items_deadline(const struct gb_tray_items *items);
int gb_tray_items_begin(struct gb_tray_items *items, uint32_t slot, uint32_t serial,
                        uint64_t deadline);
/* Transfers an owned encoded message, or preserves it on failure. */
int gb_tray_items_message(struct gb_tray_items *items, uint32_t slot,
                          struct gb_bus_message *message);
void gb_tray_items_sent(struct gb_tray_items *items, uint32_t slot);
int gb_tray_items_finish(struct gb_tray_items *items, uint32_t slot, uint32_t serial,
                         const struct gb_bus_packet *packet, const struct gb_tray_properties *view);
int gb_tray_items_fail(struct gb_tray_items *items, uint32_t slot, uint32_t serial, int error,
                       uint64_t retry);
int gb_tray_items_change(struct gb_tray_items *items, uint32_t slot,
                         const struct gb_bus_packet *packet, const struct gb_tray_properties *view);
int gb_tray_items_invalidate(struct gb_tray_items *items, uint32_t slot, uint16_t fields);
int gb_tray_items_delay(struct gb_tray_items *items, uint32_t slot, int error, uint64_t retry);
void gb_tray_items_clear(struct gb_tray_items *items);
void gb_tray_items_release(struct gb_tray_items *items);
#endif
