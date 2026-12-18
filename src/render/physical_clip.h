#ifndef GAYBAR_RENDER_PHYSICAL_CLIP_H
#define GAYBAR_RENDER_PHYSICAL_CLIP_H
#include "damage.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkRegion.h"
/* The output transform is identity here. Damage clips are integer, hard-edged
 * and unioned once, so overlapping rectangles never blend a primitive twice. */
static inline bool gb_physical_region(SkRegion *region, const gb_damage *d)
{
    if (d->count == 1) {
        auto r = d->rects[0];
        return region->setRect(SkIRect::MakeLTRB(r.l, r.t, r.r, r.b));
    }
    SkIRect rs[GB_DAMAGE_RECTS];
    for (uint32_t i = 0; i < d->count; ++i) {
        auto r = d->rects[i];
        rs[i] = SkIRect::MakeLTRB(r.l, r.t, r.r, r.b);
    }
    return region->setRects(rs, (int)d->count) || d->count == 0;
}
#endif
