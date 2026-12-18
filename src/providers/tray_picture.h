#ifndef GAYBAR_PROVIDERS_TRAY_PICTURE_H
#define GAYBAR_PROVIDERS_TRAY_PICTURE_H
#include "tray_state.h"
#include <string.h>

struct gb_tray_picture {
    const uint8_t *storage;
    const struct gb_tray_pixmap *entries;
    uint32_t count;
};
struct gb_tray_icon_spec {
    struct gb_tray_picture picture;
    struct gb_bytes name, theme_path;
    uint32_t valid_frames;
};
static inline enum gb_tray_property gb_tray_picture_field(unsigned role)
{
    static const enum gb_tray_property fields[GB_TRAY_ICON_FAMILIES] = {
        GB_TRAY_ICON_PIXMAP, GB_TRAY_OVERLAY_PIXMAP, GB_TRAY_ATTENTION_PIXMAP, GB_TRAY_TOOLTIP};
    return fields[role];
}
static inline enum gb_tray_property gb_tray_icon_name_field(unsigned role)
{
    static const enum gb_tray_property fields[GB_TRAY_ICON_FAMILIES] = {
        GB_TRAY_ICON_NAME, GB_TRAY_OVERLAY_NAME, GB_TRAY_ATTENTION_NAME, GB_TRAY_TOOLTIP};
    return fields[role];
}
static inline enum gb_tray_text gb_tray_icon_text_slot(unsigned role)
{
    static const enum gb_tray_text slots[GB_TRAY_ICON_FAMILIES] = {
        GB_TRAY_TEXT_ICON, GB_TRAY_TEXT_OVERLAY, GB_TRAY_TEXT_ATTENTION, GB_TRAY_TEXT_TOOLTIP_ICON};
    return slots[role];
}
static inline uint16_t gb_tray_icon_watch_mask(unsigned role)
{
    return (uint16_t)((1U << gb_tray_picture_field(role)) | (1U << gb_tray_icon_name_field(role)) |
                      (1U << GB_TRAY_ICON_THEME_PATH));
}
static inline struct gb_tray_picture gb_tray_picture_get(const struct gb_tray_state *s,
                                                         unsigned role)
{
    enum gb_tray_property field = gb_tray_picture_field(role);
    struct gb_tray_saved_property value;
    if ((s->usable & (1U << field)) && gb_tray_state_get(s, field, &value) == 1)
        return (struct gb_tray_picture){value.storage.data, value.images, value.image_count};
    return (struct gb_tray_picture){};
}
static inline const struct gb_tray_pixmap *gb_tray_picture_next(struct gb_tray_picture p,
                                                                uint32_t *at)
{
    while (*at < p.count) {
        const struct gb_tray_pixmap *v = p.entries + (*at)++;
        if (!v->issues)
            return v;
    }
    return nullptr;
}
static inline uint32_t gb_tray_picture_valid_count(struct gb_tray_picture p)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < p.count; ++i)
        count += !p.entries[i].issues;
    return count;
}
/* Compare only the representations consumed by rendering, preserving original
 * ordinals. A message can replace property provenance or tooltip text while
 * every displayed byte and dimension stays the same. */
static inline bool gb_tray_picture_equal(struct gb_tray_picture a, struct gb_tray_picture b)
{
    uint32_t ai = 0, bi = 0;
    for (;;) {
        const struct gb_tray_pixmap *x = gb_tray_picture_next(a, &ai);
        const struct gb_tray_pixmap *y = gb_tray_picture_next(b, &bi);
        if (!x || !y)
            return !x && !y;
        if (x->ordinal != y->ordinal || x->width != y->width || x->height != y->height ||
            x->pixels.length != y->pixels.length ||
            memcmp(a.storage + x->pixels.offset, b.storage + y->pixels.offset, x->pixels.length))
            return false;
    }
}
static inline bool gb_tray_icon_bytes_same(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static inline struct gb_tray_icon_spec gb_tray_icon_spec_get(const struct gb_tray_state *s,
                                                             unsigned role)
{
    struct gb_tray_icon_spec out = {.picture = gb_tray_picture_get(s, role)};
    out.valid_frames = gb_tray_picture_valid_count(out.picture);
    enum gb_tray_property nf = gb_tray_icon_name_field(role);
    struct gb_tray_saved_property val;
    if ((s->usable & (1U << nf)) && gb_tray_state_get(s, nf, &val) == 1)
        out.name = val.text[0];
    if ((s->usable & (1U << GB_TRAY_ICON_THEME_PATH)) &&
        gb_tray_state_get(s, GB_TRAY_ICON_THEME_PATH, &val) == 1)
        out.theme_path = val.text[0];
    return out;
}
static inline struct gb_tray_icon_spec gb_tray_icon_spec_preview(const struct gb_tray_state *s,
                                                                 uint16_t fields,
                                                                 const struct gb_bus_packet *p,
                                                                 const struct gb_tray_properties *v,
                                                                 unsigned role)
{
    struct gb_tray_icon_spec out = {};
    unsigned pf = gb_tray_picture_field(role);
    if (fields & (1U << pf)) {
        if ((v->usable & (1U << pf)) && v->count[role])
            out.picture =
                (struct gb_tray_picture){p->bytes.data, v->images + v->first[role], v->count[role]};
    } else {
        out.picture = gb_tray_picture_get(s, role);
    }
    out.valid_frames = gb_tray_picture_valid_count(out.picture);

    enum gb_tray_property nf = gb_tray_icon_name_field(role);
    if (fields & (1U << nf)) {
        if (v->usable & (1U << nf)) {
            struct gb_bus_span sp = v->text[gb_tray_icon_text_slot(role)];
            out.name = (struct gb_bytes){p->bytes.data + sp.offset, sp.length};
        }
    } else {
        struct gb_tray_saved_property val;
        if ((s->usable & (1U << nf)) && gb_tray_state_get(s, nf, &val) == 1)
            out.name = val.text[0];
    }

    if (fields & (1U << GB_TRAY_ICON_THEME_PATH)) {
        if (v->usable & (1U << GB_TRAY_ICON_THEME_PATH)) {
            struct gb_bus_span sp = v->text[GB_TRAY_TEXT_THEME_PATH];
            out.theme_path = (struct gb_bytes){p->bytes.data + sp.offset, sp.length};
        }
    } else {
        struct gb_tray_saved_property val;
        if ((s->usable & (1U << GB_TRAY_ICON_THEME_PATH)) &&
            gb_tray_state_get(s, GB_TRAY_ICON_THEME_PATH, &val) == 1)
            out.theme_path = val.text[0];
    }
    return out;
}
static inline bool gb_tray_icon_spec_equal(struct gb_tray_icon_spec a, struct gb_tray_icon_spec b)
{
    return gb_tray_icon_bytes_same(a.name, b.name) &&
           gb_tray_icon_bytes_same(a.theme_path, b.theme_path) &&
           a.valid_frames == b.valid_frames &&
           (!a.valid_frames || gb_tray_picture_equal(a.picture, b.picture));
}
#endif
