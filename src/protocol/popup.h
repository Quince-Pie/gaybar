#ifndef GAYBAR_PROTOCOL_POPUP_H
#define GAYBAR_PROTOCOL_POPUP_H
#include <stdint.h>
enum : uint32_t {
    GB_POPUP_GRAB = 1u << 14,
    GB_POPUP_REACTIVE = 1u << 15,
    GB_POPUP_CURRENT = 1u << 16,
    GB_POPUP_RESIZABLE = 1u << 17,
    GB_POPUP_AUTO_WIDTH = 1u << 18,
    GB_POPUP_AUTO_HEIGHT = 1u << 19,
    GB_POPUP_POINTER = 14,
    GB_POPUP_AUTO_EDGE = 15
};
/* Low nibbles are xdg_positioner anchor and gravity (15 chooses from the
 * parent bar edge). The next six bits are the protocol's constraints. */
struct gb_popup_policy {
    uint32_t width, height, rules;
    int32_t offset_x, offset_y;
    uint64_t configure_timeout_ns;
};
struct gb_popup_rect {
    int32_t x, y, width, height;
};
#endif
