#ifndef GAYBAR_KEYBOARD_MAP_H
#define GAYBAR_KEYBOARD_MAP_H
#include "protocol/key.h"
struct gb_keymap;
int gb_keymap_create(struct gb_keymap **out, const char *locale, uint32_t text_limit);
void gb_keymap_destroy(struct gb_keymap **map);
void gb_keymap_clear(struct gb_keymap *map);
/* A successful install atomically replaces map, modifier and compose state.
 * The caller owns fd throughout. The worker maps compositor keymaps privately. */
int gb_keymap_install(struct gb_keymap *map, int fd, uint32_t extent);
bool gb_keymap_has_compose(const struct gb_keymap *map);
/* The result borrows the map's text buffer until the next translation. */
int gb_keymap_translate(struct gb_keymap *map, const struct gb_key_input *input,
                        struct gb_key_result *result);
#endif
