#include "map.h"
#include "module/buffer.h"
#include <errno.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

struct gb_keymap {
    struct xkb_keymap *layout;
    struct xkb_state *state;
    struct xkb_compose_state *compose;
    struct gb_buffer text;
    uint64_t focus;
    uint32_t depressed, latched, locked, group;
    xkb_mod_index_t mod[6];
    xkb_mod_mask_t effective;
    uint32_t modifiers;
};
int gb_keymap_create(struct gb_keymap **out, const char *locale, uint32_t limit)
{
    if (!out || !locale || !*locale || !limit)
        return -EINVAL;
    *out = nullptr;
    struct gb_keymap *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!context) {
        free(m);
        return -ENOMEM;
    }
    struct xkb_compose_table *table =
        xkb_compose_table_new_from_locale(context, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    if (table) {
        m->compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(table);
        if (!m->compose) {
            gb_keymap_destroy(&m);
            return -ENOMEM;
        }
    }
    m->text.limit = limit;
    *out = m;
    return 0;
}
void gb_keymap_destroy(struct gb_keymap **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_keymap *m = *handle;
    gb_keymap_clear(m);
    xkb_compose_state_unref(m->compose);
    gb_buffer_free(&m->text);
    free(m);
    *handle = nullptr;
}
bool gb_keymap_has_compose(const struct gb_keymap *m)
{
    return m && m->compose;
}
void gb_keymap_clear(struct gb_keymap *m)
{
    if (!m)
        return;
    xkb_state_unref(m->state);
    xkb_keymap_unref(m->layout);
    m->state = nullptr;
    m->layout = nullptr;
    m->focus = 0;
    m->depressed = m->latched = m->locked = m->group = m->effective = m->modifiers = 0;
    if (m->compose)
        xkb_compose_state_reset(m->compose);
}
int gb_keymap_install(struct gb_keymap *m, int fd, uint32_t len)
{
    if (!m || fd < 0 || !len)
        return -EINVAL;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)len)
        return -EINVAL;
    const char *bytes = mmap(nullptr, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (bytes == MAP_FAILED)
        return -errno;
    struct xkb_keymap *layout = nullptr;
    const char *end = memchr(bytes, 0, len);
    if (end) {
        /* Contexts own their interned atoms. Retire the layout's context
         * with its keymap across repeated compositor replacements. */
        struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
        if (!context) {
            munmap((void *)bytes, len);
            return -ENOMEM;
        }
        layout = xkb_keymap_new_from_buffer(context, bytes, (size_t)(end - bytes),
                                            XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        xkb_context_unref(context);
    }
    munmap((void *)bytes, len);
    if (!layout)
        return -EINVAL;
    struct xkb_state *state = xkb_state_new(layout);
    if (!state) {
        xkb_keymap_unref(layout);
        return -ENOMEM;
    }
    static const char *const names[] = {XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT,
                                        XKB_MOD_NAME_LOGO,  XKB_MOD_NAME_CAPS, XKB_MOD_NAME_NUM};
    for (unsigned i = 0; i < 6; ++i)
        m->mod[i] = xkb_keymap_mod_get_index(layout, names[i]);
    gb_keymap_clear(m);
    m->state = state;
    m->layout = layout;
    return 0;
}
static uint32_t mod_bits(const struct gb_keymap *m, xkb_mod_mask_t mask)
{
    uint32_t out = 0;
    for (unsigned i = 0; i < 6; ++i)
        if (m->mod[i] < sizeof(mask) * CHAR_BIT && (mask & ((xkb_mod_mask_t)1 << m->mod[i])))
            out |= 1u << i;
    return out;
}
static int symbol_text(struct gb_buffer *b, xkb_keysym_t sym)
{
    uint32_t cp = xkb_keysym_to_utf32(sym);
    if (cp < 32 || (cp >= 127 && cp < 160))
        return 0;
    char bytes[8];
    int n = xkb_keysym_to_utf8(sym, bytes, sizeof(bytes));
    return n > 1 ? gb_buffer_append(b, bytes, (uint32_t)n - 1) : 0;
}
static int composed_text(struct gb_keymap *m)
{
    /* XKB writes a trailing NUL. A result exactly at the declared text
     * limit still fits: reserve a separate byte for that terminator. */
    int length = xkb_compose_state_get_utf8(m->compose, nullptr, 0);
    if (length < 0)
        return -EINVAL;
    uint32_t n = (uint32_t)length;
    if (n > m->text.limit)
        return -EMSGSIZE;
    uint32_t limit = m->text.limit;
    if (limit < UINT32_MAX)
        ++m->text.limit;
    int r = gb_buffer_reserve(&m->text, n + 1);
    m->text.limit = limit;
    if (r)
        return r;
    if (xkb_compose_state_get_utf8(m->compose, (char *)m->text.data, n + 1) != length)
        return -EIO;
    m->text.length = n;
    return 0;
}
int gb_keymap_translate(struct gb_keymap *m, const struct gb_key_input *in,
                        struct gb_key_result *out)
{
    if (!m || !m->state || !in || !out || !in->focus || in->state > GB_KEY_REPEAT)
        return -EINVAL;
    if (in->code > UINT32_MAX - 8)
        return -ERANGE;
    xkb_keycode_t code = in->code + 8;
    if (m->focus != in->focus) {
        if (m->compose)
            xkb_compose_state_reset(m->compose);
        m->focus = in->focus;
    }
    if (in->depressed != m->depressed || in->latched != m->latched || in->locked != m->locked ||
        in->group != m->group) {
        xkb_state_update_mask(m->state, in->depressed, in->latched, in->locked, 0, 0, in->group);
        m->depressed = in->depressed;
        m->latched = in->latched;
        m->locked = in->locked;
        m->group = in->group;
        m->effective = xkb_state_serialize_mods(m->state, XKB_STATE_MODS_EFFECTIVE);
        m->modifiers = mod_bits(m, m->effective);
    }
    struct gb_key_result r = {.keysym = xkb_state_key_get_one_sym(m->state, code)};
    xkb_mod_mask_t mask = m->effective;
    r.modifiers = m->modifiers;
    r.consumed =
        mod_bits(m, mask & xkb_state_key_get_consumed_mods2(m->state, code, XKB_CONSUMED_MODE_GTK));
    const xkb_keysym_t *syms = nullptr;
    xkb_layout_index_t group = xkb_state_key_get_layout(m->state, code);
    if (group != XKB_LAYOUT_INVALID &&
        xkb_keymap_key_get_syms_by_level(m->layout, code, group, 0, &syms) == 1)
        r.base = xkb_keysym_to_utf32(syms[0]);
    if (xkb_keymap_key_repeats(m->layout, code))
        r.flags |= GB_KEY_REPEATABLE;
    m->text.length = 0;
    bool emit = true;
    int error = 0;
    if (m->compose && in->state != GB_KEY_RELEASE && r.keysym) {
        xkb_compose_state_feed(m->compose, r.keysym);
        enum xkb_compose_status status = xkb_compose_state_get_status(m->compose);
        if (status == XKB_COMPOSE_COMPOSING) {
            r.flags |= GB_KEY_COMPOSING;
            emit = false;
        } else if (status == XKB_COMPOSE_COMPOSED) {
            error = composed_text(m);
            emit = false;
            xkb_compose_state_reset(m->compose);
        } else if (status == XKB_COMPOSE_CANCELLED) {
            xkb_compose_state_reset(m->compose);
        }
    } else if (m->compose && xkb_compose_state_get_status(m->compose) == XKB_COMPOSE_COMPOSING) {
        r.flags |= GB_KEY_COMPOSING;
        emit = false;
    }
    if (emit && !error) {
        if (r.keysym)
            error = symbol_text(&m->text, r.keysym);
        else {
            int count = xkb_state_key_get_syms(m->state, code, &syms);
            for (int i = 0; i < count && !error; ++i)
                error = symbol_text(&m->text, syms[i]);
        }
    }
    if (error)
        return error;
    r.text = (struct gb_bytes){m->text.data, m->text.length};
    *out = r;
    return 0;
}
