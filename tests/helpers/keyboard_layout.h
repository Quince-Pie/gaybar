#ifndef GAYBAR_TEST_KEYBOARD_LAYOUT_H
#define GAYBAR_TEST_KEYBOARD_LAYOUT_H
#include "../support.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
struct keyboard_layout {
    struct xkb_keymap *keymap;
    int fd;
    uint32_t extent, shift, ctrl;
};
static inline struct keyboard_layout keyboard_layout_create(const char *layout, const char *variant)
{
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    CHECK(ctx);
    struct xkb_rule_names names = {
        .rules = "evdev", .model = "pc105", .layout = layout, .variant = variant};
    struct xkb_keymap *km = xkb_keymap_new_from_names2(ctx, &names, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    CHECK(km);
    char *text = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    CHECK(text && strlen(text) < UINT32_MAX);
    uint32_t extent = (uint32_t)strlen(text) + 1;
    int fd = memfd_create("compositor-test-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && write(fd, text, extent) == extent &&
          fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0);
    free(text);
    xkb_mod_index_t shift = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_SHIFT);
    xkb_mod_index_t ctrl = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_CTRL);
    CHECK(shift < 32 && ctrl < 32);
    xkb_context_unref(ctx);
    return (struct keyboard_layout){km, fd, extent, 1u << shift, 1u << ctrl};
}
static inline void keyboard_layout_close(struct keyboard_layout *layout)
{
    CHECK(!close(layout->fd));
    xkb_keymap_unref(layout->keymap);
}
#endif
