#ifndef GAYBAR_PROVIDERS_TRAY_STATE_H
#define GAYBAR_PROVIDERS_TRAY_STATE_H
#include "tray_item.h"

struct gb_tray_property_block;
struct gb_tray_state {
    struct gb_tray_property_block *values[GB_TRAY_PROPERTY_COUNT];
    size_t budget, allocation, peak;
    uint64_t revision, pending;
    uint16_t present, typed, usable, issues, invalidated, dirty, accepting;
};
struct gb_tray_saved_property {
    struct gb_bytes storage, text[3];
    const struct gb_tray_pixmap *images;
    const struct gb_tray_item_diagnostic *diagnostics;
    uint64_t generation;
    uint32_t serial, source, image_count, diagnostic_count;
    int32_t number;
};
/* One module thread owns the state. The default groups small property records;
 * larger properties have independent allocations. Text/pixel bytes are copied
 * once out of the transport loan. Updating another
 * property neither copies nor relocates its bytes. Image order, eligibility,
 * diagnostics and original message/key identities survive retention. */
int gb_tray_state_init(struct gb_tray_state *state, size_t allocation_bytes);
/* Input is the complete prepared decoder contract, not an unchecked wire view.
 * Stages all changed properties before publication. Quota includes old state
 * and staged replacement allocations. Failure preserves values and control
 * state (peak may increase). Direct changes fence an older pending GetAll. */
int gb_tray_state_change(struct gb_tray_state *state, const struct gb_bus_packet *packet,
                         const struct gb_tray_properties *properties);
/* Invalidating values removes their usability immediately, preserving raw
 * data for diagnostics. Repeated signals coalesce in a bitset. */
int gb_tray_state_invalidate(struct gb_tray_state *state, uint16_t properties);
/* At most one GetAll per item. The caller supplies a nonreused request token
 * and qualifies the item ID, connection generation and unique sender before
 * completion. Only properties untouched since begin can take this reply. */
int gb_tray_state_fetch_begin(struct gb_tray_state *state, uint64_t token);
int gb_tray_state_fetch_finish(struct gb_tray_state *state, uint64_t token,
                               const struct gb_bus_packet *packet,
                               const struct gb_tray_properties *properties);
int gb_tray_state_fetch_fail(struct gb_tray_state *state, uint64_t token);
/* Borrow survives until this property changes or state release. Eligibility
 * is in state masks; even unusable values retain their diagnostic view.
 * Image spans are relative to out.storage, not the former transport packet. */
int gb_tray_state_get(const struct gb_tray_state *state, enum gb_tray_property property,
                      struct gb_tray_saved_property *out);
void gb_tray_state_release(struct gb_tray_state *state);
#endif
