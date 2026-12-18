#include "fixture.h"
static void tiny(void)
{
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, 5);
    unsigned char wire[512];
    struct gb_render_patch_op op = {.kind = GB_PATCH_SCROLL, .node = 3, .scroll = {23.0, 24.0}};
    size_t minimum = sizeof(struct patch_state) + sizeof(struct patch_scroll_entry);
    s.scene_limit = minimum - 1;
    assert(submit(&s, &sc, wire, sizeof wire, &op, 1, NULL) == -ENOSPC);
    assert(!sc.active.patch && sc.admitted == 1 && !s.scene_used && !im.references);
    s.scene_limit = minimum;
    assert(!submit(&s, &sc, wire, sizeof wire, &op, 1, NULL));
    assert(s.scene_used == minimum && sc.active.patch->packed_mask == (1u << SCROLL_ROWS));
    const struct patch_scroll_entry *v = find_row(sc.active.patch, SCROLL_ROWS, 3);
    assert(v && v->x == 23 && v->y == 24);
    printf("singleton scroll %zu bytes, exact limit and one byte below\n", minimum);
    free_fixture(&im, &sc, &s);
}
static void mixed(void)
{
    enum { TEXT = 256, BG = 100, BYTES = 1024, SPACE = 131 };
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, BG * SPACE);
    unsigned char *wire = malloc(1 << 20);
    struct gb_render_patch_op ops[TEXT];
    char word[BYTES];
    memset(word, 'r', BYTES);
    for (unsigned i = 0; i < TEXT; i++)
        ops[i] = (struct gb_render_patch_op){
            .kind = GB_PATCH_TEXT, .node = i, .text = {(const uint8_t *)word, BYTES}};
    assert(!submit(&s, &sc, wire, 1 << 20, ops, TEXT, NULL));
    sc.dirty_text_count = 0;
    struct asset held = sc.active;
    patch_state_acquire(held.patch);
    uint64_t base = sc.admitted;
    size_t used = s.scene_used;
    memset(word, 'n', BYTES);
    ops[0].node = 193;
    for (unsigned i = 0; i < BG; i++)
        ops[i + 1] =
            (struct gb_render_patch_op){.kind = GB_PATCH_BG, .node = i * SPACE, .param = 500 + i};
    unsigned pages = held.patch->domains[TEXT_ROWS].head->count, width = TEXT / pages;
    assert(width == 16 || width == 64);
    size_t delta = sizeof(struct patch_state) + sizeof(struct overlay_head) +
                   pages * sizeof(struct overlay_slot) + sizeof(struct overlay_leaf) +
                   (size_t)width * (sizeof(struct patch_text_entry) + BYTES) +
                   BG * sizeof(struct packed_visual);
    s.scene_limit = used + delta - 1;
    assert(submit(&s, &sc, wire, 1 << 20, ops, BG + 1, NULL) == -ENOSPC);
    assert(sc.active.patch == held.patch && sc.admitted == base && s.scene_used == used);
    s.scene_limit = used + delta;
    assert(!submit(&s, &sc, wire, 1 << 20, ops, BG + 1, NULL));
    assert(sc.active.patch->packed_mask == (1u << VISUAL_ROWS) && s.scene_used == used + delta);
    assert(asset_text(&held, 193)->text.data[0] == 'r' &&
           asset_text(&sc.active, 193)->text.data[0] == 'n');
    for (unsigned i = 0; i < BG; i++)
        assert(asset_background(&sc.active, i * SPACE) == 500 + i &&
               asset_background(&held, i * SPACE) == 0x1234321);
    printf("held mixed snapshot used %zu, staged ranked TEXT plus packed VISUAL %zu bytes; exact "
           "and one byte below\n",
           used, delta);
    patch_state_release(held.patch);
    s.scene_limit = SIZE_MAX;
    struct gb_render_patch_op update = {.kind = GB_PATCH_BG, .node = SPACE, .param = 77};
    assert(!submit(&s, &sc, wire, 1 << 20, &update, 1, NULL));
    for (unsigned i = 0; i < BG; i++)
        assert(asset_background(&sc.active, i * SPACE) == (i == 1 ? 77 : 500 + i));
    free(wire);
    free_fixture(&im, &sc, &s);
}
int main(void)
{
    tiny();
    mixed();
}
