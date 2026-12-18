#include "fixture.h"
static struct gb_render_patch_op txt(uint64_t n, const char *s)
{
    return (struct gb_render_patch_op){
        .kind = GB_PATCH_TEXT, .node = n, .text = {(const uint8_t *)s, (uint32_t)strlen(s)}};
}
static struct gb_render_patch_op bg(uint64_t n, unsigned v, bool clear)
{
    return (struct gb_render_patch_op){
        .kind = GB_PATCH_BG, .node = n, .param = v, .flags = clear ? GB_PATCH_BG_CLEAR_VISUAL : 0};
}
static struct gb_render_patch_op vis(uint64_t n, unsigned bg, const struct gb_visual_style *v)
{
    return (struct gb_render_patch_op){.kind = GB_PATCH_VISUAL,
                                       .node = n,
                                       .param = bg,
                                       .visual = {(const uint8_t *)v, sizeof(*v)}};
}
static struct gb_render_patch_op scroll_(uint64_t n, double x, double y)
{
    return (struct gb_render_patch_op){.kind = GB_PATCH_SCROLL, .node = n, .scroll = {x, y}};
}
static void text_is(const struct asset *a, unsigned node, const char *expected, uint64_t revision)
{
    uint64_t found = 0;
    const struct gb_text_run *r = asset_text_version(a, node, &found);
    assert(r && found == revision && r->text.length == strlen(expected));
    assert(!r->text.length || !memcmp(r->text.data, expected, r->text.length));
}
int main(void)
{
    struct gb_scene_image img = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&img, &sc, &s, 101);
    img.base_style.opacity = 0.875;
    struct gb_visual_style paint = gb_visual_style_default();
    paint.opacity = 0.625f;
    unsigned char wire[8192];
    uint64_t offender = 0;
    struct gb_render_patch_op first[] = {txt(71, "A"), vis(30, 1, &paint), bg(45, 10, false),
                                         scroll_(99, 2, 3)};
    assert(!submit(&s, &sc, wire, sizeof wire, first, 4, &offender));
    struct asset held = sc.active;
    patch_state_acquire(held.patch);
    size_t first_bytes = s.scene_used;
    struct gb_render_patch_op turn[] = {txt(71, "A"),      txt(12, "base"),  vis(45, 3, &paint),
                                        txt(71, "B"),      bg(30, 7, false), scroll_(99, 8, 7),
                                        bg(45, 9, true),   txt(71, "A"),     bg(45, 19, false),
                                        scroll_(99, 1, 6), txt(98, "")};
    assert(!submit(&s, &sc, wire, sizeof wire, turn, sizeof turn / sizeof *turn, &offender));
    memset(wire, 0xab, sizeof wire);
    text_is(&sc.active, 71, "A", 3);
    text_is(&sc.active, 12, "base", 1);
    text_is(&sc.active, 98, "", 3);
    text_is(&held, 71, "A", 2);
    text_is(&held, 12, "base", 1);
    assert(asset_visual(&sc.active, 30)->opacity == 0.625f &&
           asset_background(&sc.active, 30) == 7);
    assert(!asset_visual(&sc.active, 45) && asset_background(&sc.active, 45) == 19);
    assert(asset_visual(&held, 30)->opacity == 0.625f && asset_background(&held, 30) == 1);
    assert(asset_visual(&held, 45)->opacity == 0.875f && asset_background(&held, 45) == 10);
    assert(sc.active.patch->scroll_count == 1 && scroll_at(sc.active.patch, 0)->x == 1 &&
           scroll_at(sc.active.patch, 0)->y == 6);
    assert(scroll_at(held.patch, 0)->x == 2 && scroll_at(held.patch, 0)->y == 3);
    struct gb_render_patch_op repeated[] = {txt(71, "A"), txt(71, "A")};
    assert(!submit(&s, &sc, wire, sizeof wire, repeated, 2, &offender));
    text_is(&sc.active, 71, "A", 3);
    struct gb_render_patch_op empty[] = {txt(71, "A"), txt(71, ""), txt(71, "")};
    assert(!submit(&s, &sc, wire, sizeof wire, empty, 3, &offender));
    text_is(&sc.active, 71, "", 5);
    size_t before = s.scene_used;
    struct patch_state *before_state = sc.active.patch;
    uint64_t rev = sc.admitted;
    struct gb_render_patch_op late[] = {txt(71, "wrong"), txt(96, "\xff"), txt(96, "valid now")};
    assert(submit(&s, &sc, wire, sizeof wire, late, 3, &offender) == -EILSEQ && offender == 96);
    assert(sc.active.patch == before_state && sc.admitted == rev && before == s.scene_used);
    text_is(&sc.active, 71, "", 5);
    struct gb_visual_style malformed = gb_visual_style_default();
    malformed.opacity = 2;
    struct gb_render_patch_op bad_style[] = {vis(45, 23, &malformed), bg(45, 0, true)};
    assert(submit(&s, &sc, wire, sizeof wire, bad_style, 2, &offender) < 0 && offender == 45 &&
           sc.active.patch == before_state);
    struct gb_render_patch_op bad_key[] = {txt(71, "wrong"), bg(104, 0, false)};
    assert(submit(&s, &sc, wire, sizeof wire, bad_key, 2, &offender) == -EINVAL &&
           offender == 104 && sc.active.patch == before_state);
    assert(sc.dirty_text_count == 3);
    patch_state_acquire(before_state);
    s.scene_limit = s.scene_used;
    struct gb_render_patch_op budget[] = {txt(71, "more contents and a different version")};
    assert(submit(&s, &sc, wire, sizeof wire, budget, 1, &offender) == -ENOSPC);
    assert(sc.active.patch == before_state && sc.admitted == rev && s.scene_used == before);
    s.scene_limit = SIZE_MAX;
    assert(!submit(&s, &sc, wire, sizeof wire, budget, 1, &offender));
    text_is(&sc.active, 71, "more contents and a different version", 6);
    assert(s.scene_used > first_bytes);
    patch_state_release(before_state);
    patch_state_release(held.patch);
    assert(sc.active.patch->references == 1 && img.references == 1);
    free_fixture(&img, &sc, &s);
    puts("Unordered mixed operations, history-sensitive text revisions, component-wise visual and "
         "scroll folds, retained old owner and raw bytes, first invalid op, unchanged state after "
         "validation/quota failure, retry, image/root releases passed.");
}
