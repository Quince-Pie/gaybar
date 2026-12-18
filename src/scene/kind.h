#ifndef GAYBAR_SCENE_KIND_H
#define GAYBAR_SCENE_KIND_H
#include <stdint.h>
enum gb_view_kind : uint8_t {
    GB_VIEW_ROW,
    GB_VIEW_COLUMN,
    GB_VIEW_GRID,
    GB_VIEW_OVERLAY,
    GB_VIEW_SCROLL,
    GB_VIEW_TRIBAND,
    GB_VIEW_FITS,
    GB_VIEW_POPUP,
    GB_VIEW_TEXT,
    GB_VIEW_IMAGE,
    GB_VIEW_PROVIDER,
    GB_VIEW_REFERENCE,
    GB_VIEW_REPEAT
};
#endif
