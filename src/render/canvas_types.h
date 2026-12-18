#ifndef GAYBAR_RENDER_CANVAS_TYPES_H
#define GAYBAR_RENDER_CANVAS_TYPES_H
#include "protocol/color.h"
#include <stdint.h>
#ifdef __cplusplus
class SkCanvas;
class SkImage;
#else
typedef struct SkCanvas SkCanvas;
typedef struct SkImage SkImage;
#endif
/* GPU texture transfers one SkImage reference. The CPU preparation owner
 * supplies its complete F16 level charge. Other Skia draws use ImageProvider. */
struct gb_canvas {
    SkCanvas *canvas;
    void *owner;
    SkImage *(*texture)(void *owner, const SkImage *source, uint64_t bytes);
    const struct gb_damage *damage;
    bool draw_damage_rects;
    enum gb_color_encoding encoding;
    uint32_t subpixel;
};
#endif
