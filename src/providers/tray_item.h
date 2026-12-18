#ifndef GAYBAR_PROVIDERS_TRAY_ITEM_H
#define GAYBAR_PROVIDERS_TRAY_ITEM_H
#include "module/bus_wire.h"

enum gb_tray_property : uint8_t {
    GB_TRAY_CATEGORY,
    GB_TRAY_ID,
    GB_TRAY_TITLE,
    GB_TRAY_STATUS,
    GB_TRAY_WINDOW_ID,
    GB_TRAY_ICON_THEME_PATH,
    GB_TRAY_MENU,
    GB_TRAY_ITEM_IS_MENU,
    GB_TRAY_ICON_NAME,
    GB_TRAY_ICON_PIXMAP,
    GB_TRAY_OVERLAY_NAME,
    GB_TRAY_OVERLAY_PIXMAP,
    GB_TRAY_ATTENTION_NAME,
    GB_TRAY_ATTENTION_PIXMAP,
    GB_TRAY_ATTENTION_MOVIE,
    GB_TRAY_TOOLTIP,
    GB_TRAY_PROPERTY_COUNT
};
enum gb_tray_text : uint8_t {
    GB_TRAY_TEXT_CATEGORY,
    GB_TRAY_TEXT_ID,
    GB_TRAY_TEXT_TITLE,
    GB_TRAY_TEXT_STATUS,
    GB_TRAY_TEXT_THEME_PATH,
    GB_TRAY_TEXT_MENU,
    GB_TRAY_TEXT_ICON,
    GB_TRAY_TEXT_OVERLAY,
    GB_TRAY_TEXT_ATTENTION,
    GB_TRAY_TEXT_MOVIE,
    GB_TRAY_TEXT_TOOLTIP_ICON,
    GB_TRAY_TEXT_TOOLTIP_TITLE,
    GB_TRAY_TEXT_TOOLTIP_DESCRIPTION,
    GB_TRAY_TEXT_COUNT
};
enum gb_tray_icon_family : uint8_t {
    GB_TRAY_ICON,
    GB_TRAY_OVERLAY,
    GB_TRAY_ATTENTION,
    GB_TRAY_TOOLTIP_ICON,
    GB_TRAY_ICON_FAMILIES
};
enum gb_tray_category : uint8_t {
    GB_TRAY_CATEGORY_UNKNOWN,
    GB_TRAY_APPLICATION,
    GB_TRAY_COMMUNICATIONS,
    GB_TRAY_SYSTEM_SERVICES,
    GB_TRAY_HARDWARE
};
enum gb_tray_status : uint8_t {
    GB_TRAY_STATUS_UNKNOWN,
    GB_TRAY_PASSIVE,
    GB_TRAY_ACTIVE,
    GB_TRAY_NEEDS_ATTENTION
};
enum gb_tray_item_issue : uint8_t {
    GB_TRAY_BAD_TYPE = 1,
    GB_TRAY_DUPLICATE_PROPERTY,
    GB_TRAY_BAD_CATEGORY,
    GB_TRAY_BAD_STATUS,
    GB_TRAY_BAD_MENU_PATH,
    GB_TRAY_BAD_DIMENSIONS,
    GB_TRAY_BAD_PIXEL_BYTES,
    GB_TRAY_CHANGED_AND_INVALIDATED
};
enum : uint8_t {
    GB_TRAY_PIXMAP_DIMENSIONS = 1,
    GB_TRAY_PIXMAP_BYTES = 2,
    GB_TRAY_PIXMAP_DUPLICATE = 4,
    GB_TRAY_PIXMAP_INVALIDATED = 8
};
struct gb_tray_pixmap {
    int32_t width, height;
    struct gb_bus_span pixels;
    uint32_t ordinal;
    enum gb_tray_icon_family family;
    uint8_t issues;
    uint16_t reserved;
};
struct gb_tray_item_diagnostic {
    uint32_t key_offset, element; /* Original property key; UINT32_MAX for non-image errors. */
    enum gb_tray_property property;
    enum gb_tray_item_issue issue;
    uint16_t reserved;
};
static_assert(sizeof(struct gb_tray_pixmap) == 24);
static_assert(sizeof(struct gb_tray_item_diagnostic) == 12);
struct gb_tray_properties {
    struct gb_bus_span text[GB_TRAY_TEXT_COUNT];
    uint32_t source[GB_TRAY_PROPERTY_COUNT];
    uint16_t present, typed, usable, issues, invalidated;
    int32_t window_id; /* Preserved metadata; never used for Wayland activation. */
    enum gb_tray_category category;
    enum gb_tray_status status;
    uint8_t item_is_menu, reserved;
    uint32_t first[GB_TRAY_ICON_FAMILIES], count[GB_TRAY_ICON_FAMILIES];
    struct gb_tray_pixmap *images;
    uint32_t image_count, image_capacity;
    struct gb_tray_item_diagnostic *diagnostics;
    uint32_t diagnostic_count, diagnostic_capacity;
};
enum gb_tray_item_message : uint32_t {
    GB_TRAY_ITEM_SNAPSHOT,
    GB_TRAY_ITEM_CHANGED,
    GB_TRAY_ITEM_PROPERTY,
    GB_TRAY_ITEM_STATUS_SIGNAL
};
/* Requires a packet/header loan. Strings/pixels borrow that packet; only image
 * and diagnostic metadata are owned. Budget includes this view and old/new
 * metadata capacities during growth. Source order and representation ordinals
 * are retained, including equal-size frames. Do not mutate ownership fields.
 * 0 returns a complete view, 1 ignores another interface's PropertiesChanged,
 * negative errors preserve out. Release owned metadata before reuse.
 * usable is prepared eligibility: bad scalars/duplicates are cleared; typed
 * image arrays retain valid neighbors and mark each unusable representation.
 * Invalidated changes override a simultaneous value and produce a diagnostic. */
int gb_tray_item_read(const struct gb_bus_packet *packet, const struct gb_bus_header *header,
                      enum gb_tray_item_message message, enum gb_tray_property property,
                      uint32_t allocation_bytes, struct gb_tray_properties *out);
void gb_tray_item_release(struct gb_tray_properties *view);
#endif
