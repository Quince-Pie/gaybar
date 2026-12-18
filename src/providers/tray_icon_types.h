#ifndef GAYBAR_PROVIDERS_TRAY_ICON_TYPES_H
#define GAYBAR_PROVIDERS_TRAY_ICON_TYPES_H
#include "protocol/pixels.h"
#include "tray_picture.h"
enum tray_icon_source : uint8_t {
    TRAY_ICON_SRC_PIXMAP,
    TRAY_ICON_SRC_QUERY,
    TRAY_ICON_SRC_ENCODED
};
struct tray_icon_task {
    struct tray_icon_task *previous, *next;
    uint64_t handle;
    uint32_t slot, catalog, count;
    enum gb_tray_icon_family role;
    enum tray_icon_source source;
    bool is_menu;
    bool retired;
};
struct tray_icons {
    struct gb_module_grant grant;
    struct tray_icon_task *first, *last, *current;
    struct gb_pixel_encoder encoder;
    struct gb_tray_picture picture; /* Borrowed only while generating one command. */
    uint64_t *handles;
    struct tray_icon_task **members;
    uint32_t capacity, count, raw, logical, retry_slot;
    uint32_t encoded_sent, encoded_total;
    size_t allocation, limit;
    uint64_t pending, retry_at, drop_retry;
    enum gb_image_command command;
    bool located, retrying, first_turn;
    uint8_t query_buf[1664];
};
#endif
