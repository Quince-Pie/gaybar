#include "tray_state.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t text_first[GB_TRAY_PROPERTY_COUNT] = {0, 1, 2, 3, 0, 4, 5, 0,
                                                           6, 0, 7, 0, 8, 0, 9, 10};
static const uint8_t text_count[GB_TRAY_PROPERTY_COUNT] = {1, 1, 1, 1, 0, 1, 1, 0,
                                                           1, 0, 1, 0, 1, 0, 1, 3};
/* Supported GCC/Clang lower this to native/wasm ctz. The mask is nonzero at
 * every call; WASI libc does not yet supply the C23 stdbit header. */
static unsigned take_field(uint16_t *mask)
{
    unsigned field = (unsigned)__builtin_ctz((unsigned)*mask);
    *mask &= (uint16_t)(*mask - 1U);
    return field;
}
static int family(unsigned field)
{
    switch (field) {
    case GB_TRAY_ICON_PIXMAP:
        return GB_TRAY_ICON;
    case GB_TRAY_OVERLAY_PIXMAP:
        return GB_TRAY_OVERLAY;
    case GB_TRAY_ATTENTION_PIXMAP:
        return GB_TRAY_ATTENTION;
    case GB_TRAY_TOOLTIP:
        return GB_TRAY_TOOLTIP_ICON;
    default:
        return -1;
    }
}
#include "tray_state_grouped.h"
static int apply(struct gb_tray_state *s, const struct gb_bus_packet *p,
                 const struct gb_tray_properties *v, uint16_t replace)
{
    if (!replace)
        return 0;
    if (s->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    int r = apply_values(s, p, v, replace);
    if (r)
        return r;
#define REPLACE_MASK(name) s->name = (uint16_t)((s->name & ~replace) | (v->name & replace))
    REPLACE_MASK(present);
    REPLACE_MASK(typed);
    REPLACE_MASK(usable);
    REPLACE_MASK(issues);
    REPLACE_MASK(invalidated);
#undef REPLACE_MASK
    ++s->revision;
    return 0;
}
int gb_tray_state_init(struct gb_tray_state *s, size_t budget)
{
    if (!s || budget < sizeof(*s))
        return -GB_EINVAL;
    *s = (struct gb_tray_state){
        .budget = budget, .allocation = sizeof(*s), .peak = sizeof(*s), .dirty = UINT16_MAX};
    return 0;
}
int gb_tray_state_change(struct gb_tray_state *s, const struct gb_bus_packet *p,
                         const struct gb_tray_properties *v)
{
    if (!s || !p || !v)
        return -GB_EINVAL;
    uint16_t changed = v->present | v->invalidated;
    int r = apply(s, p, v, changed);
    if (!r) {
        s->accepting &= (uint16_t)~changed;
        s->dirty = (uint16_t)((s->dirty & ~changed) | v->invalidated);
    }
    return r;
}
int gb_tray_state_invalidate(struct gb_tray_state *s, uint16_t fields)
{
    if (!s)
        return -GB_EINVAL;
    if (!fields)
        return 0;
    if (s->revision == UINT64_MAX)
        return -GB_EOVERFLOW;
    s->usable &= (uint16_t)~fields;
    s->invalidated |= fields;
    s->dirty |= fields;
    s->accepting &= (uint16_t)~fields;
    ++s->revision;
    return 0;
}
int gb_tray_state_fetch_begin(struct gb_tray_state *s, uint64_t token)
{
    if (!s || !token)
        return -GB_EINVAL;
    if (s->pending)
        return -GB_EBUSY;
    if (!s->dirty)
        return 0;
    s->pending = token;
    s->accepting = UINT16_MAX;
    s->dirty = 0;
    return 1;
}
int gb_tray_state_fetch_finish(struct gb_tray_state *s, uint64_t token,
                               const struct gb_bus_packet *p, const struct gb_tray_properties *v)
{
    if (!s || !p || !v || !token)
        return -GB_EINVAL;
    if (s->pending != token)
        return 0;
    uint16_t accept = s->accepting;
    int r = apply(s, p, v, accept);
    if (r)
        return r;
    s->dirty = (uint16_t)((s->dirty & ~accept) | (v->invalidated & accept));
    s->pending = 0;
    s->accepting = 0;
    return 1;
}
int gb_tray_state_fetch_fail(struct gb_tray_state *s, uint64_t token)
{
    if (!s || !token)
        return -GB_EINVAL;
    if (s->pending != token)
        return 0;
    s->dirty |= s->accepting;
    s->pending = 0;
    s->accepting = 0;
    return 1;
}
void gb_tray_state_release(struct gb_tray_state *s)
{
    if (!s)
        return;
    for (unsigned f = 0; f < GB_TRAY_PROPERTY_COUNT; ++f)
        discard(s, s->values[f]);
    *s = (struct gb_tray_state){};
}
