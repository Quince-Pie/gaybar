#ifndef GAYBAR_PROVIDERS_TRAY_MENU_STORE_H
#define GAYBAR_PROVIDERS_TRAY_MENU_STORE_H
#include "module/bus_menu.h"
#include "protocol/error.h"
#include "protocol/value.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

/* Contiguous pre-order extent array + open-addressed ID hash index + compacted
 * byte arena. */
struct tray_icon_task;

struct gb_tray_menu_cursor {
    uint32_t next_index;
};

struct gb_tray_menu_slice {
    uint32_t offset, length;
};

struct gb_tray_menu_item_view {
    int32_t id, parent_id;
    uint16_t depth, present, usable, issues;
    int32_t toggle_state;
    bool enabled, effective_enabled;
    bool visible, effective_visible;
    bool is_separator, has_submenu;
    bool expanded, publish_visible;
    uint8_t mnemonic;
    struct gb_bytes label, raw_label, shortcut;
    struct gb_bytes toggle_type, disposition;
    struct gb_bytes icon_name, icon_data;
    struct tray_icon_task *icon_task;
};

struct gb_tray_menu_row {
    int32_t id, parent_id;
    uint32_t parent_index, subtree_size;
    uint16_t depth, present, usable, issues;
    int32_t toggle_state;
    bool enabled, effective_enabled;
    bool visible, effective_visible;
    bool is_separator, has_submenu, children_submenu;
    bool expanded, publish_visible;
    uint8_t mnemonic;
    struct gb_tray_menu_slice label, raw_label, shortcut;
    struct gb_tray_menu_slice toggle_type, disposition;
    struct gb_tray_menu_slice icon_name, icon_data;
    struct tray_icon_task *icon_task;
};

struct gb_tray_menu_id_slot {
    uint32_t hash;
    int32_t id;
    uint32_t row_index;
};

struct gb_tray_menu_store {
    struct gb_tray_menu_row *rows;
    struct gb_tray_menu_id_slot *index;
    uint8_t *arena;
    uint32_t count, capacity, index_cap;
    uint32_t arena_len, arena_cap, arena_dead;
    size_t budget, allocation, peak;
    uint32_t revision, repaired, published_count;
    uint64_t model_text_bytes, published_text_bytes;
    bool published_has_icons;
    void (*retire_icon)(void *ctx, struct tray_icon_task *task);
    void *icon_ctx;
};

static inline uint32_t gb_tray_menu_hash_id(int32_t id)
{
    uint32_t x = (uint32_t)id;
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    return (x >> 16) ^ x;
}

static inline bool gb_tray_menu_bytes_eq(struct gb_bytes a, const char *lit)
{
    size_t n = strlen(lit);
    return a.length == n && (!n || !memcmp(a.data, lit, n));
}

static inline struct gb_bytes gb_tray_menu_pkt_span(const uint8_t *pkt, struct gb_bus_span s)
{
    return (struct gb_bytes){s.length ? pkt + s.offset : nullptr, s.length};
}

/* Strip single '_' mnemonic markers and unescape "__" -> "_". */
static inline uint32_t gb_tray_menu_clean_label(struct gb_bytes raw, uint8_t *dst,
                                                uint8_t *mnemonic_out)
{
    uint8_t mnem = 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < raw.length; ++i) {
        if (raw.data[i] == '_') {
            if (i + 1 < raw.length && raw.data[i + 1] == '_') {
                if (dst)
                    dst[out] = '_';
                ++out;
                ++i;
            } else if (i + 1 < raw.length && !mnem) {
                mnem = raw.data[i + 1];
            }
        } else {
            if (dst)
                dst[out] = raw.data[i];
            ++out;
        }
    }
    if (mnemonic_out)
        *mnemonic_out = mnem;
    return out;
}

static inline uint32_t gb_tray_menu_shortcut_len(const uint8_t *pkt,
                                                 const struct gb_bus_span *spans, uint32_t first,
                                                 uint32_t count)
{
    (void)pkt;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (i)
            ++total;
        total += spans[first + i].length;
    }
    return total;
}

static inline void gb_tray_menu_shortcut_write(const uint8_t *pkt, const struct gb_bus_span *spans,
                                               uint32_t first, uint32_t count, uint8_t *dst)
{
    uint32_t off = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (i)
            dst[off++] = '+';
        struct gb_bus_span s = spans[first + i];
        if (s.length) {
            memcpy(dst + off, pkt + s.offset, s.length);
            off += s.length;
        }
    }
}

static inline struct gb_bytes gb_tray_menu_norm_disposition(struct gb_bytes raw, uint16_t usable,
                                                            uint32_t *repaired)
{
    if (!(usable & GB_MENU_PROP_DISPOSITION) || !raw.length || gb_tray_menu_bytes_eq(raw, "normal"))
        return GB_BYTES_LITERAL("normal");
    if (gb_tray_menu_bytes_eq(raw, "informative") || gb_tray_menu_bytes_eq(raw, "warning") ||
        gb_tray_menu_bytes_eq(raw, "alert"))
        return raw;
    if (repaired)
        ++(*repaired);
    return GB_BYTES_LITERAL("normal");
}

static inline struct gb_bytes gb_tray_menu_norm_toggle(struct gb_bytes raw, uint16_t usable,
                                                       uint32_t *repaired)
{
    if (!(usable & GB_MENU_PROP_TOGGLE_TYPE) || !raw.length)
        return (struct gb_bytes){};
    if (gb_tray_menu_bytes_eq(raw, "checkmark") || gb_tray_menu_bytes_eq(raw, "radio"))
        return raw;
    if (repaired)
        ++(*repaired);
    return (struct gb_bytes){};
}

static inline struct gb_bytes gb_tray_menu_submenu_arrow(bool has_submenu, bool expanded)
{
    if (!has_submenu)
        return (struct gb_bytes){};
    return expanded ? GB_BYTES_LITERAL("\xe2\x96\xbe") : GB_BYTES_LITERAL("\xe2\x96\xb8");
}

static inline uint32_t gb_tray_menu_display_prefix(uint16_t depth, bool is_separator,
                                                   struct gb_bytes toggle_type,
                                                   int32_t toggle_state, uint8_t out[40])
{
    if (is_separator) {
        /* 12 * U+2500 BOX DRAWINGS LIGHT HORIZONTAL = 36 UTF-8 bytes */
        static const char sep[] = "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                                  "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                                  "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80";
        if (out)
            memcpy(out, sep, sizeof(sep) - 1u);
        return sizeof(sep) - 1u;
    }
    uint32_t len = 0;
    uint16_t nest = depth > 1u ? (uint16_t)(depth - 1u) : 0u;
    if (nest > 8u)
        nest = 8u;
    uint32_t spaces = (uint32_t)nest * 2u;
    if (out && spaces)
        memset(out, ' ', spaces);
    len += spaces;
    if (toggle_state == 1) {
        if (gb_tray_menu_bytes_eq(toggle_type, "checkmark")) {
            if (out)
                memcpy(out + len, "\xe2\x9c\x93 ", 4);
            len += 4;
        } else if (gb_tray_menu_bytes_eq(toggle_type, "radio")) {
            if (out)
                memcpy(out + len, "\xe2\x80\xa2 ", 4);
            len += 4;
        }
    }
    return len;
}

static inline uint32_t gb_tray_menu_display_label_len(uint16_t depth, bool is_separator,
                                                      struct gb_bytes toggle_type,
                                                      int32_t toggle_state, uint32_t label_len)
{
    uint32_t pfx =
        gb_tray_menu_display_prefix(depth, is_separator, toggle_type, toggle_state, nullptr);
    return is_separator ? pfx : pfx + label_len;
}

static inline uint32_t gb_tray_menu_format_display_label(const struct gb_tray_menu_item_view *iv,
                                                         uint8_t *dst)
{
    uint32_t pfx = gb_tray_menu_display_prefix(iv->depth, iv->is_separator, iv->toggle_type,
                                               iv->toggle_state, dst);
    if (iv->is_separator)
        return pfx;
    if (dst && iv->label.length)
        memcpy(dst + pfx, iv->label.data, iv->label.length);
    return pfx + iv->label.length;
}

static inline int gb_tray_menu_charge(struct gb_tray_menu_store *m, size_t add)
{
    if (add > m->budget - m->allocation)
        return -GB_ENOSPC;
    m->allocation += add;
    if (m->allocation > m->peak)
        m->peak = m->allocation;
    return 0;
}

static inline void gb_tray_menu_credit(struct gb_tray_menu_store *m, size_t sub)
{
    m->allocation -= sub;
}

static inline void gb_tray_menu_store_init(struct gb_tray_menu_store *m, size_t budget,
                                           void (*retire_icon)(void *, struct tray_icon_task *),
                                           void *icon_ctx)
{
    *m = (struct gb_tray_menu_store){.budget = budget >= sizeof(*m) ? budget : sizeof(*m),
                                     .allocation = sizeof(*m),
                                     .peak = sizeof(*m),
                                     .retire_icon = retire_icon,
                                     .icon_ctx = icon_ctx};
}

static inline struct gb_bytes gb_tray_menu_slice_bytes(const struct gb_tray_menu_store *m,
                                                       struct gb_tray_menu_slice s)
{
    return (struct gb_bytes){s.length ? m->arena + s.offset : nullptr, s.length};
}

static inline uint64_t gb_tray_menu_row_text_bytes(const struct gb_tray_menu_row *r)
{
    return (uint64_t)r->label.length + r->raw_label.length + (r->mnemonic ? 1u : 0u) +
           r->shortcut.length + r->toggle_type.length + r->disposition.length + r->icon_name.length;
}

static inline int gb_tray_menu_arena_reserve(struct gb_tray_menu_store *m, uint32_t extra)
{
    uint32_t need;
    if (ckd_add(&need, m->arena_len, extra))
        return -GB_EOVERFLOW;
    if (need <= m->arena_cap)
        return 0;
    uint32_t cap = m->arena_cap ? m->arena_cap : 256;
    while (cap < need) {
        if (cap > UINT32_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    if ((size_t)cap > m->budget - m->allocation)
        return -GB_ENOSPC;
    uint8_t *next = malloc(cap);
    if (!next)
        return -GB_ENOMEM;
    if (m->arena_len)
        memcpy(next, m->arena, m->arena_len);
    if (m->allocation + cap > m->peak)
        m->peak = m->allocation + cap;
    free(m->arena);
    m->allocation = m->allocation - m->arena_cap + cap;
    m->arena = next;
    m->arena_cap = cap;
    return 0;
}

static inline int gb_tray_menu_arena_put(struct gb_tray_menu_store *m, struct gb_bytes src,
                                         struct gb_tray_menu_slice *out)
{
    if (!src.length) {
        *out = (struct gb_tray_menu_slice){};
        return 0;
    }
    int r = gb_tray_menu_arena_reserve(m, src.length);
    if (r)
        return r;
    memcpy(m->arena + m->arena_len, src.data, src.length);
    *out = (struct gb_tray_menu_slice){m->arena_len, src.length};
    m->arena_len += src.length;
    return 0;
}

static inline int gb_tray_menu_arena_compact(struct gb_tray_menu_store *m)
{
    if (!m->arena_dead || m->arena_dead < m->arena_len / 2 || m->arena_dead < 1024)
        return 0;
    uint32_t live = m->arena_len - m->arena_dead;
    uint32_t cap = live ? live : 64;
    if ((size_t)cap > m->budget - m->allocation)
        return 0;
    uint8_t *fresh = malloc(cap);
    if (!fresh)
        return 0;
    if (m->allocation + cap > m->peak)
        m->peak = m->allocation + cap;
    uint32_t off = 0;
    for (uint32_t i = 0; i < m->count; ++i) {
        struct gb_tray_menu_row *r = &m->rows[i];
        struct gb_tray_menu_slice *slices[7] = {&r->label,       &r->raw_label,   &r->shortcut,
                                                &r->toggle_type, &r->disposition, &r->icon_name,
                                                &r->icon_data};
        for (unsigned k = 0; k < 7; ++k) {
            if (!slices[k]->length) {
                slices[k]->offset = 0;
                continue;
            }
            memcpy(fresh + off, m->arena + slices[k]->offset, slices[k]->length);
            slices[k]->offset = off;
            off += slices[k]->length;
        }
    }
    free(m->arena);
    m->allocation = m->allocation - m->arena_cap + cap;
    m->arena = fresh;
    m->arena_cap = cap;
    m->arena_len = off;
    m->arena_dead = 0;
    return 0;
}

static inline int gb_tray_menu_index_rebuild(struct gb_tray_menu_store *m, uint32_t min_rows)
{
    uint32_t need_cap = 8;
    while (need_cap < min_rows * 2) {
        if (need_cap > UINT32_MAX / 2)
            return -GB_EOVERFLOW;
        need_cap *= 2;
    }
    if (need_cap > m->index_cap) {
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)need_cap, sizeof(*m->index)))
            return -GB_EOVERFLOW;
        if (bytes > m->budget - m->allocation)
            return -GB_ENOSPC;
        struct gb_tray_menu_id_slot *idx = malloc(bytes);
        if (!idx)
            return -GB_ENOMEM;
        if (m->allocation + bytes > m->peak)
            m->peak = m->allocation + bytes;
        free(m->index);
        m->allocation = m->allocation - (size_t)m->index_cap * sizeof(*m->index) + bytes;
        m->index = idx;
        m->index_cap = need_cap;
    }
    if (!m->index_cap)
        return 0;
    for (uint32_t i = 0; i < m->index_cap; ++i)
        m->index[i].row_index = UINT32_MAX;
    uint32_t mask = m->index_cap - 1;
    for (uint32_t i = 0; i < m->count; ++i) {
        uint32_t h = gb_tray_menu_hash_id(m->rows[i].id);
        uint32_t at = h & mask;
        while (m->index[at].row_index != UINT32_MAX)
            at = (at + 1) & mask;
        m->index[at] = (struct gb_tray_menu_id_slot){h, m->rows[i].id, i};
    }
    return 0;
}

static inline bool gb_tray_menu_id_lookup(const struct gb_tray_menu_store *m, int32_t id,
                                          uint32_t *row_out)
{
    if (!m->count || !m->index_cap)
        return false;
    uint32_t h = gb_tray_menu_hash_id(id), mask = m->index_cap - 1, at = h & mask;
    while (m->index[at].row_index != UINT32_MAX) {
        if (m->index[at].hash == h && m->index[at].id == id) {
            if (row_out)
                *row_out = m->index[at].row_index;
            return true;
        }
        at = (at + 1) & mask;
    }
    return false;
}

static inline int gb_tray_menu_rows_reserve(struct gb_tray_menu_store *m, uint32_t needed)
{
    if (needed <= m->capacity)
        return 0;
    uint32_t cap = m->capacity ? m->capacity : 16;
    while (cap < needed) {
        if (cap > UINT32_MAX / 2) {
            cap = needed;
            break;
        }
        cap *= 2;
    }
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)cap, sizeof(*m->rows)))
        return -GB_EOVERFLOW;
    if (bytes > m->budget - m->allocation)
        return -GB_ENOSPC;
    struct gb_tray_menu_row *next = malloc(bytes);
    if (!next)
        return -GB_ENOMEM;
    if (m->count)
        memcpy(next, m->rows, (size_t)m->count * sizeof(*m->rows));
    if (m->allocation + bytes > m->peak)
        m->peak = m->allocation + bytes;
    free(m->rows);
    m->allocation = m->allocation - (size_t)m->capacity * sizeof(*m->rows) + bytes;
    m->rows = next;
    m->capacity = cap;
    return 0;
}

static inline void gb_tray_menu_recompute_derived(struct gb_tray_menu_store *m)
{
    uint64_t text = 0, pub_text = 0;
    uint32_t pub_count = 0;
    bool pub_has_icons = false;
    for (uint32_t i = 0; i < m->count; ++i)
        m->rows[i].subtree_size = 1;
    for (uint32_t i = m->count; i > 1; --i) {
        uint32_t idx = i - 1;
        uint32_t p = m->rows[idx].parent_index;
        m->rows[p].subtree_size += m->rows[idx].subtree_size;
    }
    for (uint32_t i = 0; i < m->count; ++i) {
        struct gb_tray_menu_row *r = &m->rows[i];
        r->has_submenu = r->children_submenu || r->subtree_size > 1;
        if (i == 0) {
            r->effective_enabled = r->enabled;
            r->effective_visible = r->visible;
            r->publish_visible = r->effective_visible;
        } else {
            const struct gb_tray_menu_row *p = &m->rows[r->parent_index];
            r->effective_enabled = p->effective_enabled && r->enabled && !r->is_separator;
            r->effective_visible = p->effective_visible && r->visible;
            r->publish_visible = p->publish_visible &&
                                 (r->parent_index == 0 || (p->expanded && p->has_submenu)) &&
                                 r->effective_visible;
            uint64_t base_row_bytes = gb_tray_menu_row_text_bytes(r);
            text += base_row_bytes;
            if (r->publish_visible) {
                ++pub_count;
                if (r->icon_name.length > 0 || r->icon_data.length > 0)
                    pub_has_icons = true;
                struct gb_bytes ttype = gb_tray_menu_slice_bytes(m, r->toggle_type);
                struct gb_bytes arrow =
                    gb_tray_menu_submenu_arrow(r->has_submenu, r->expanded && r->has_submenu);
                pub_text += base_row_bytes +
                            gb_tray_menu_display_label_len(r->depth, r->is_separator, ttype,
                                                           r->toggle_state, r->label.length) +
                            arrow.length;
            }
        }
    }
    m->model_text_bytes = text;
    m->published_count = pub_count;
    m->published_text_bytes = pub_text;
    m->published_has_icons = pub_has_icons;
}

static inline int gb_tray_menu_populate_row(struct gb_tray_menu_store *m,
                                            struct gb_tray_menu_row *dst, const uint8_t *pkt,
                                            const struct gb_bus_menu_view *view,
                                            const struct gb_bus_menu_node *src, uint32_t *repaired)
{
    struct gb_bytes kind_b = gb_tray_menu_pkt_span(pkt, src->kind_text);
    bool is_sep = (src->usable & GB_MENU_PROP_TYPE) && gb_tray_menu_bytes_eq(kind_b, "separator");
    if ((src->usable & GB_MENU_PROP_TYPE) && kind_b.length && !is_sep &&
        !gb_tray_menu_bytes_eq(kind_b, "standard"))
        ++(*repaired);

    struct gb_bytes cdisp = gb_tray_menu_pkt_span(pkt, src->children_display);
    bool sub =
        (src->usable & GB_MENU_PROP_CHILDREN_DISPLAY) && gb_tray_menu_bytes_eq(cdisp, "submenu");

    struct gb_bytes raw_lbl = (src->usable & GB_MENU_PROP_LABEL)
                                  ? gb_tray_menu_pkt_span(pkt, src->label)
                                  : (struct gb_bytes){};
    uint8_t mnem = 0;
    uint32_t clean_len = gb_tray_menu_clean_label(raw_lbl, nullptr, &mnem);

    struct gb_bytes toggle_b = gb_tray_menu_norm_toggle(
        gb_tray_menu_pkt_span(pkt, src->toggle_type), src->usable, repaired);
    struct gb_bytes disp_b = gb_tray_menu_norm_disposition(
        gb_tray_menu_pkt_span(pkt, src->disposition), src->usable, repaired);
    struct gb_bytes iname_b = (src->usable & GB_MENU_PROP_ICON_NAME)
                                  ? gb_tray_menu_pkt_span(pkt, src->icon_name)
                                  : (struct gb_bytes){};
    struct gb_bytes idata_b = (src->usable & GB_MENU_PROP_ICON_DATA)
                                  ? gb_tray_menu_pkt_span(pkt, src->icon_data)
                                  : (struct gb_bytes){};
    uint32_t sc_len = (src->usable & GB_MENU_PROP_SHORTCUT)
                          ? gb_tray_menu_shortcut_len(pkt, view->shortcuts, src->shortcut_first,
                                                      src->shortcut_count)
                          : 0;

    uint32_t total_add = clean_len + raw_lbl.length + sc_len + toggle_b.length + disp_b.length +
                         iname_b.length + idata_b.length;
    int r = gb_tray_menu_arena_reserve(m, total_add);
    if (r)
        return r;

    dst->present = src->present;
    dst->usable = src->usable;
    dst->issues = src->issues;
    dst->enabled = (src->usable & GB_MENU_PROP_ENABLED) ? src->enabled : true;
    dst->visible = (src->usable & GB_MENU_PROP_VISIBLE) ? src->visible : true;
    dst->toggle_state = (src->usable & GB_MENU_PROP_TOGGLE_STATE) ? src->toggle_state : -1;
    dst->is_separator = is_sep;
    dst->children_submenu = sub;
    dst->mnemonic = mnem;

    if (clean_len) {
        gb_tray_menu_clean_label(raw_lbl, m->arena + m->arena_len, nullptr);
        dst->label = (struct gb_tray_menu_slice){m->arena_len, clean_len};
        m->arena_len += clean_len;
    } else
        dst->label = (struct gb_tray_menu_slice){};

    (void)gb_tray_menu_arena_put(m, raw_lbl, &dst->raw_label);
    if (sc_len) {
        gb_tray_menu_shortcut_write(pkt, view->shortcuts, src->shortcut_first, src->shortcut_count,
                                    m->arena + m->arena_len);
        dst->shortcut = (struct gb_tray_menu_slice){m->arena_len, sc_len};
        m->arena_len += sc_len;
    } else
        dst->shortcut = (struct gb_tray_menu_slice){};

    (void)gb_tray_menu_arena_put(m, toggle_b, &dst->toggle_type);
    (void)gb_tray_menu_arena_put(m, disp_b, &dst->disposition);
    (void)gb_tray_menu_arena_put(m, iname_b, &dst->icon_name);
    (void)gb_tray_menu_arena_put(m, idata_b, &dst->icon_data);
    return 0;
}

static inline void gb_tray_menu_store_clear(struct gb_tray_menu_store *m)
{
    if (m->retire_icon) {
        for (uint32_t i = 0; i < m->count; ++i)
            if (m->rows[i].icon_task) {
                m->retire_icon(m->icon_ctx, m->rows[i].icon_task);
                m->rows[i].icon_task = nullptr;
            }
    }
    m->count = 0;
    m->arena_len = 0;
    m->arena_dead = 0;
    m->revision = 0;
    m->repaired = 0;
    m->published_count = 0;
    m->model_text_bytes = 0;
    m->published_text_bytes = 0;
    m->published_has_icons = false;
    if (m->index_cap)
        for (uint32_t i = 0; i < m->index_cap; ++i)
            m->index[i].row_index = UINT32_MAX;
}

static inline void gb_tray_menu_store_release(struct gb_tray_menu_store *m)
{
    gb_tray_menu_store_clear(m);
    free(m->rows);
    free(m->index);
    free(m->arena);
    *m = (struct gb_tray_menu_store){};
}

/* Apply a full (expected_root_id == 0) or partial subtree GetLayout reply. */
static inline int gb_tray_menu_store_apply_layout(struct gb_tray_menu_store *m,
                                                  int32_t expected_root_id, const uint8_t *pkt,
                                                  const struct gb_bus_menu_view *view)
{
    if (!view || !view->node_count)
        return -GB_EPROTO;

    if (expected_root_id != 0 && m->count > 0) {
        uint32_t target_idx;
        if (!gb_tray_menu_id_lookup(m, expected_root_id, &target_idx) || target_idx == 0)
            return 0; /* Subtree target no longer exists; ignore stale partial reply. */

        /* Build replacement subtree into a temporary store within remaining budget */
        size_t rem_budget =
            m->budget > m->allocation ? m->budget - m->allocation + sizeof(*m) : sizeof(*m);
        struct gb_tray_menu_store sub;
        gb_tray_menu_store_init(&sub, rem_budget, nullptr, nullptr);
        int r = gb_tray_menu_rows_reserve(&sub, view->node_count);
        if (!r)
            r = gb_tray_menu_index_rebuild(&sub, view->node_count);
        if (r) {
            gb_tray_menu_store_release(&sub);
            return r;
        }
        uint32_t *raw_map = calloc(view->node_count, sizeof(uint32_t));
        if (!raw_map) {
            gb_tray_menu_store_release(&sub);
            return -GB_ENOMEM;
        }
        uint32_t rep = view->issues;
        uint16_t base_depth = m->rows[target_idx].depth;
        for (uint32_t i = 0; i < view->node_count; ++i)
            raw_map[i] = UINT32_MAX;

        for (uint32_t i = 0; i < view->node_count; ++i) {
            const struct gb_bus_menu_node *src = &view->nodes[i];
            int32_t nid = src->id;
            if (i == 0) {
                if (nid != expected_root_id) {
                    nid = expected_root_id;
                    ++rep;
                }
            } else {
                if (src->parent >= i || raw_map[src->parent] == UINT32_MAX) {
                    ++rep;
                    continue;
                }
                if (nid <= 0 || gb_tray_menu_id_lookup(&sub, nid, nullptr)) {
                    ++rep;
                    continue;
                }
                uint32_t existing_idx;
                if (gb_tray_menu_id_lookup(m, nid, &existing_idx) &&
                    (existing_idx < target_idx ||
                     existing_idx >= target_idx + m->rows[target_idx].subtree_size)) {
                    ++rep;
                    continue;
                }
            }
            uint32_t out_idx = sub.count;
            uint32_t prev_idx = 0;
            bool was_expanded =
                nid > 0 && gb_tray_menu_id_lookup(m, nid, &prev_idx) && m->rows[prev_idx].expanded;
            struct gb_tray_menu_row row = {
                .id = nid,
                .parent_index = i == 0 ? m->rows[target_idx].parent_index : raw_map[src->parent],
                .parent_id =
                    i == 0 ? m->rows[target_idx].parent_id : sub.rows[raw_map[src->parent]].id,
                .depth = (uint16_t)(base_depth + (i == 0 ? 0
                                                         : sub.rows[raw_map[src->parent]].depth -
                                                               base_depth + 1)),
                .expanded = was_expanded,
            };
            r = gb_tray_menu_populate_row(&sub, &row, pkt, view, src, &rep);
            if (r) {
                free(raw_map);
                gb_tray_menu_store_release(&sub);
                return r;
            }
            sub.rows[out_idx] = row;
            sub.count++;
            raw_map[i] = out_idx;
            uint32_t h = gb_tray_menu_hash_id(nid), mask = sub.index_cap - 1, at = h & mask;
            while (sub.index[at].row_index != UINT32_MAX)
                at = (at + 1) & mask;
            sub.index[at] = (struct gb_tray_menu_id_slot){h, nid, out_idx};
        }
        free(raw_map);

        uint32_t old_span = m->rows[target_idx].subtree_size;
        uint32_t new_span = sub.count;
        uint32_t new_total = m->count - old_span + new_span;
        r = gb_tray_menu_rows_reserve(m, new_total);
        if (!r)
            r = gb_tray_menu_arena_reserve(m, sub.arena_len);
        if (!r)
            r = gb_tray_menu_index_rebuild(m, new_total);
        if (r) {
            gb_tray_menu_store_release(&sub);
            return r;
        }
        if (m->allocation + sub.allocation - sizeof(sub) > m->peak)
            m->peak = m->allocation + sub.allocation - sizeof(sub);

        /* Retire replaced subtree icons & mark arena slices dead */
        for (uint32_t k = target_idx; k < target_idx + old_span; ++k) {
            if (m->retire_icon && m->rows[k].icon_task) {
                m->retire_icon(m->icon_ctx, m->rows[k].icon_task);
                m->rows[k].icon_task = nullptr;
            }
            m->arena_dead += m->rows[k].label.length + m->rows[k].raw_label.length +
                             m->rows[k].shortcut.length + m->rows[k].toggle_type.length +
                             m->rows[k].disposition.length + m->rows[k].icon_name.length +
                             m->rows[k].icon_data.length;
        }
        uint32_t arena_base = m->arena_len;
        if (sub.arena_len) {
            memcpy(m->arena + arena_base, sub.arena, sub.arena_len);
            m->arena_len += sub.arena_len;
        }
        int32_t delta = (int32_t)new_span - (int32_t)old_span;
        uint32_t tail_start = target_idx + old_span;
        uint32_t tail_count = m->count - tail_start;
        if (tail_count && delta != 0) {
            memmove(m->rows + target_idx + new_span, m->rows + tail_start,
                    (size_t)tail_count * sizeof(*m->rows));
            for (uint32_t k = target_idx + new_span; k < new_total; ++k) {
                if (m->rows[k].parent_index >= tail_start)
                    m->rows[k].parent_index = (uint32_t)((int32_t)m->rows[k].parent_index + delta);
            }
        }
        for (uint32_t k = 0; k < new_span; ++k) {
            struct gb_tray_menu_row rcopy = sub.rows[k];
            if (k > 0)
                rcopy.parent_index += target_idx;
            struct gb_tray_menu_slice *sl[7] = {
                &rcopy.label,       &rcopy.raw_label, &rcopy.shortcut, &rcopy.toggle_type,
                &rcopy.disposition, &rcopy.icon_name, &rcopy.icon_data};
            for (unsigned s = 0; s < 7; ++s)
                if (sl[s]->length)
                    sl[s]->offset += arena_base;
            m->rows[target_idx + k] = rcopy;
        }
        m->count = new_total;
        m->revision = view->revision;
        m->repaired += rep;
        gb_tray_menu_store_release(&sub);
        (void)gb_tray_menu_index_rebuild(m, m->count);
        gb_tray_menu_recompute_derived(m);
        (void)gb_tray_menu_arena_compact(m);
        return 1;
    }

    /* Full layout replacement into staged store so failure preserves old state */
    struct gb_tray_menu_store staged;
    gb_tray_menu_store_init(&staged, m->budget, m->retire_icon, m->icon_ctx);
    int r = gb_tray_menu_rows_reserve(&staged, view->node_count);
    if (!r)
        r = gb_tray_menu_index_rebuild(&staged, view->node_count);
    if (r) {
        gb_tray_menu_store_release(&staged);
        return r;
    }
    uint32_t *raw_map = calloc(view->node_count, sizeof(uint32_t));
    if (!raw_map) {
        gb_tray_menu_store_release(&staged);
        return -GB_ENOMEM;
    }
    for (uint32_t i = 0; i < view->node_count; ++i)
        raw_map[i] = UINT32_MAX;

    uint32_t rep = view->issues;
    for (uint32_t i = 0; i < view->node_count; ++i) {
        const struct gb_bus_menu_node *src = &view->nodes[i];
        int32_t nid = src->id;
        uint32_t p_idx = UINT32_MAX;
        int32_t p_id = -1;
        uint16_t depth = 0;
        if (i == 0) {
            if (nid != 0) {
                nid = 0;
                ++rep;
            }
        } else {
            if (src->parent >= i || raw_map[src->parent] == UINT32_MAX) {
                ++rep;
                continue;
            }
            p_idx = raw_map[src->parent];
            p_id = staged.rows[p_idx].id;
            depth = (uint16_t)(staged.rows[p_idx].depth + 1);
            if (nid <= 0 || gb_tray_menu_id_lookup(&staged, nid, nullptr)) {
                ++rep;
                continue;
            }
        }
        uint32_t out_idx = staged.count;
        uint32_t prev_idx = 0;
        bool was_expanded =
            nid > 0 && gb_tray_menu_id_lookup(m, nid, &prev_idx) && m->rows[prev_idx].expanded;
        struct gb_tray_menu_row row = {.id = nid,
                                       .parent_id = p_id,
                                       .parent_index = p_idx,
                                       .depth = depth,
                                       .expanded = was_expanded};
        r = gb_tray_menu_populate_row(&staged, &row, pkt, view, src, &rep);
        if (r) {
            free(raw_map);
            gb_tray_menu_store_release(&staged);
            return r;
        }
        staged.rows[out_idx] = row;
        staged.count++;
        raw_map[i] = out_idx;
        uint32_t h = gb_tray_menu_hash_id(nid), mask = staged.index_cap - 1, at = h & mask;
        while (staged.index[at].row_index != UINT32_MAX)
            at = (at + 1) & mask;
        staged.index[at] = (struct gb_tray_menu_id_slot){h, nid, out_idx};
    }
    free(raw_map);
    staged.revision = view->revision;
    staged.repaired = rep;
    gb_tray_menu_recompute_derived(&staged);

    size_t combined_peak = m->allocation + staged.allocation - sizeof(staged);
    if (combined_peak < m->peak)
        combined_peak = m->peak;
    if (combined_peak < staged.peak)
        combined_peak = staged.peak;
    gb_tray_menu_store_release(m);
    *m = staged;
    m->peak = combined_peak;
    return 1;
}

static inline int gb_tray_menu_store_update_props(struct gb_tray_menu_store *m, const uint8_t *pkt,
                                                  const struct gb_bus_menu_view *view,
                                                  bool *icons_dirty)
{
    if (!m->count)
        return 0;
    uint32_t rep = view->issues;
    bool changed = false;

    for (uint32_t i = 0; i < view->node_count; ++i) {
        const struct gb_bus_menu_node *u = &view->nodes[i];
        uint32_t idx;
        if (!gb_tray_menu_id_lookup(m, u->id, &idx))
            continue;
        struct gb_tray_menu_row *r = &m->rows[idx];
        r->present |= u->present;
        r->issues |= u->issues;

        if (u->usable & GB_MENU_PROP_TYPE) {
            struct gb_bytes kb = gb_tray_menu_pkt_span(pkt, u->kind_text);
            r->is_separator = gb_tray_menu_bytes_eq(kb, "separator");
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_ENABLED) {
            r->enabled = u->enabled;
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_VISIBLE) {
            r->visible = u->visible;
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_TOGGLE_STATE) {
            r->toggle_state = u->toggle_state;
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_CHILDREN_DISPLAY) {
            struct gb_bytes cb = gb_tray_menu_pkt_span(pkt, u->children_display);
            r->children_submenu = gb_tray_menu_bytes_eq(cb, "submenu");
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_LABEL) {
            struct gb_bytes raw_lbl = gb_tray_menu_pkt_span(pkt, u->label);
            uint8_t mnem = 0;
            uint32_t clen = gb_tray_menu_clean_label(raw_lbl, nullptr, &mnem);
            int err = gb_tray_menu_arena_reserve(m, clen + raw_lbl.length);
            if (err)
                return err;
            m->arena_dead += r->label.length + r->raw_label.length;
            if (clen) {
                gb_tray_menu_clean_label(raw_lbl, m->arena + m->arena_len, nullptr);
                r->label = (struct gb_tray_menu_slice){m->arena_len, clen};
                m->arena_len += clen;
            } else
                r->label = (struct gb_tray_menu_slice){};
            (void)gb_tray_menu_arena_put(m, raw_lbl, &r->raw_label);
            r->mnemonic = mnem;
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_SHORTCUT) {
            uint32_t slen = gb_tray_menu_shortcut_len(pkt, view->shortcuts, u->shortcut_first,
                                                      u->shortcut_count);
            int err = gb_tray_menu_arena_reserve(m, slen);
            if (err)
                return err;
            m->arena_dead += r->shortcut.length;
            if (slen) {
                gb_tray_menu_shortcut_write(pkt, view->shortcuts, u->shortcut_first,
                                            u->shortcut_count, m->arena + m->arena_len);
                r->shortcut = (struct gb_tray_menu_slice){m->arena_len, slen};
                m->arena_len += slen;
            } else
                r->shortcut = (struct gb_tray_menu_slice){};
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_TOGGLE_TYPE) {
            struct gb_bytes tb = gb_tray_menu_norm_toggle(
                gb_tray_menu_pkt_span(pkt, u->toggle_type), u->usable, &rep);
            m->arena_dead += r->toggle_type.length;
            int err = gb_tray_menu_arena_put(m, tb, &r->toggle_type);
            if (err)
                return err;
            changed = true;
        }
        if (u->usable & GB_MENU_PROP_DISPOSITION) {
            struct gb_bytes db = gb_tray_menu_norm_disposition(
                gb_tray_menu_pkt_span(pkt, u->disposition), u->usable, &rep);
            m->arena_dead += r->disposition.length;
            int err = gb_tray_menu_arena_put(m, db, &r->disposition);
            if (err)
                return err;
            changed = true;
        }
        if (u->usable & (GB_MENU_PROP_ICON_NAME | GB_MENU_PROP_ICON_DATA)) {
            if (u->usable & GB_MENU_PROP_ICON_NAME) {
                struct gb_bytes inb = gb_tray_menu_pkt_span(pkt, u->icon_name);
                m->arena_dead += r->icon_name.length;
                int err = gb_tray_menu_arena_put(m, inb, &r->icon_name);
                if (err)
                    return err;
            }
            if (u->usable & GB_MENU_PROP_ICON_DATA) {
                struct gb_bytes idb = gb_tray_menu_pkt_span(pkt, u->icon_data);
                m->arena_dead += r->icon_data.length;
                int err = gb_tray_menu_arena_put(m, idb, &r->icon_data);
                if (err)
                    return err;
            }
            if (m->retire_icon && r->icon_task) {
                m->retire_icon(m->icon_ctx, r->icon_task);
                r->icon_task = nullptr;
            }
            if (icons_dirty)
                *icons_dirty = true;
            changed = true;
        }
    }

    for (uint32_t i = 0; i < view->removed_count; ++i) {
        const struct gb_bus_menu_removed *rem = &view->removed[i];
        uint32_t idx;
        if (!gb_tray_menu_id_lookup(m, rem->id, &idx))
            continue;
        struct gb_tray_menu_row *r = &m->rows[idx];
        uint16_t mask = rem->mask;
        if (mask & GB_MENU_PROP_TYPE)
            r->is_separator = false;
        if (mask & GB_MENU_PROP_ENABLED)
            r->enabled = true;
        if (mask & GB_MENU_PROP_VISIBLE)
            r->visible = true;
        if (mask & GB_MENU_PROP_TOGGLE_STATE)
            r->toggle_state = -1;
        if (mask & GB_MENU_PROP_CHILDREN_DISPLAY)
            r->children_submenu = false;
        if (mask & GB_MENU_PROP_LABEL) {
            m->arena_dead += r->label.length + r->raw_label.length;
            r->label = r->raw_label = (struct gb_tray_menu_slice){};
            r->mnemonic = 0;
        }
        if (mask & GB_MENU_PROP_SHORTCUT) {
            m->arena_dead += r->shortcut.length;
            r->shortcut = (struct gb_tray_menu_slice){};
        }
        if (mask & GB_MENU_PROP_TOGGLE_TYPE) {
            m->arena_dead += r->toggle_type.length;
            r->toggle_type = (struct gb_tray_menu_slice){};
        }
        if (mask & GB_MENU_PROP_DISPOSITION) {
            m->arena_dead += r->disposition.length;
            (void)gb_tray_menu_arena_put(m, GB_BYTES_LITERAL("normal"), &r->disposition);
        }
        if (mask & (GB_MENU_PROP_ICON_NAME | GB_MENU_PROP_ICON_DATA)) {
            if (mask & GB_MENU_PROP_ICON_NAME) {
                m->arena_dead += r->icon_name.length;
                r->icon_name = (struct gb_tray_menu_slice){};
            }
            if (mask & GB_MENU_PROP_ICON_DATA) {
                m->arena_dead += r->icon_data.length;
                r->icon_data = (struct gb_tray_menu_slice){};
            }
            if (m->retire_icon && r->icon_task) {
                m->retire_icon(m->icon_ctx, r->icon_task);
                r->icon_task = nullptr;
            }
            if (icons_dirty)
                *icons_dirty = true;
        }
        changed = true;
    }

    m->repaired += rep;
    if (changed) {
        gb_tray_menu_recompute_derived(m);
        (void)gb_tray_menu_arena_compact(m);
    }
    return changed ? 1 : 0;
}

static inline uint32_t gb_tray_menu_store_item_count(const struct gb_tray_menu_store *m)
{
    return m->count > 1 ? m->count - 1 : 0;
}

static inline void gb_tray_menu_row_to_view(const struct gb_tray_menu_store *m,
                                            const struct gb_tray_menu_row *r,
                                            struct gb_tray_menu_item_view *out)
{
    *out =
        (struct gb_tray_menu_item_view){.id = r->id,
                                        .parent_id = r->parent_id,
                                        .depth = r->depth,
                                        .present = r->present,
                                        .usable = r->usable,
                                        .issues = r->issues,
                                        .toggle_state = r->toggle_state,
                                        .enabled = r->enabled,
                                        .effective_enabled = r->effective_enabled,
                                        .visible = r->visible,
                                        .effective_visible = r->effective_visible,
                                        .is_separator = r->is_separator,
                                        .has_submenu = r->has_submenu,
                                        .expanded = r->expanded && r->has_submenu,
                                        .publish_visible = r->publish_visible,
                                        .mnemonic = r->mnemonic,
                                        .label = gb_tray_menu_slice_bytes(m, r->label),
                                        .raw_label = gb_tray_menu_slice_bytes(m, r->raw_label),
                                        .shortcut = gb_tray_menu_slice_bytes(m, r->shortcut),
                                        .toggle_type = gb_tray_menu_slice_bytes(m, r->toggle_type),
                                        .disposition = gb_tray_menu_slice_bytes(m, r->disposition),
                                        .icon_name = gb_tray_menu_slice_bytes(m, r->icon_name),
                                        .icon_data = gb_tray_menu_slice_bytes(m, r->icon_data),
                                        .icon_task = r->icon_task};
}

static inline bool gb_tray_menu_store_find(const struct gb_tray_menu_store *m, int32_t id,
                                           struct gb_tray_menu_item_view *out)
{
    uint32_t idx;
    if (!gb_tray_menu_id_lookup(m, id, &idx))
        return false;
    if (out)
        gb_tray_menu_row_to_view(m, &m->rows[idx], out);
    return true;
}

static inline bool gb_tray_menu_store_at(const struct gb_tray_menu_store *m, uint32_t item_ordinal,
                                         struct gb_tray_menu_item_view *out)
{
    if (item_ordinal + 1 >= m->count)
        return false;
    gb_tray_menu_row_to_view(m, &m->rows[item_ordinal + 1], out);
    return true;
}

static inline void gb_tray_menu_cursor_begin(const struct gb_tray_menu_store *m,
                                             struct gb_tray_menu_cursor *c)
{
    c->next_index = m->count > 1 ? 1u : m->count;
}

static inline bool gb_tray_menu_cursor_next(const struct gb_tray_menu_store *m,
                                            struct gb_tray_menu_cursor *c,
                                            struct gb_tray_menu_item_view *out)
{
    if (c->next_index >= m->count)
        return false;
    gb_tray_menu_row_to_view(m, &m->rows[c->next_index++], out);
    return true;
}

static inline bool gb_tray_menu_store_set_icon(struct gb_tray_menu_store *m, int32_t id,
                                               struct tray_icon_task *task)
{
    uint32_t idx;
    if (!gb_tray_menu_id_lookup(m, id, &idx))
        return false;
    m->rows[idx].icon_task = task;
    return true;
}

static inline bool gb_tray_menu_store_set_expanded(struct gb_tray_menu_store *m, int32_t id,
                                                   bool expanded)
{
    uint32_t idx;
    if (id <= 0 || !gb_tray_menu_id_lookup(m, id, &idx))
        return false;
    if (m->rows[idx].expanded != expanded) {
        m->rows[idx].expanded = expanded;
        gb_tray_menu_recompute_derived(m);
    }
    return true;
}

#endif
