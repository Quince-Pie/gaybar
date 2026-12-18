#include "fixture.h"
enum { N = 137, VERSIONS = 4, STEPS = 140, MAXOPS = 127, TEXTS = 7, STYLES = 4 };
struct observed {
    unsigned text, style, bg;
    uint64_t revision;
    bool has_scroll;
    double x, y;
};
static const char *const words[TEXTS] = {"base",
                                         "a",
                                         "A",
                                         "123456789",
                                         "",
                                         "identical word twice",
                                         "wxyz: many payload bytes for set/overwrite"};
static uint32_t rng(uint32_t *r)
{
    *r ^= *r << 13;
    *r ^= *r >> 17;
    *r ^= *r << 5;
    return *r;
}
static void eq(const struct asset *a, const struct observed *expect)
{
    for (unsigned k = 0; k < N; k++) {
        uint64_t v = 0;
        const struct gb_text_run *t = asset_text_version(a, k, &v);
        const struct observed *o = expect + k;
        assert(t && v == o->revision && t->text.length == strlen(words[o->text]) &&
               (!t->text.length || !memcmp(t->text.data, words[o->text], t->text.length)));
        const struct gb_visual_style *s = asset_visual(a, k);
        assert((o->style == 0   ? s && s->opacity == 0.875f
                : o->style == 1 ? !s
                                : s && s->opacity == (o->style - 1) * 0.125f) &&
               asset_background(a, k) == o->bg);
        const struct patch_scroll_entry *e = NULL;
#ifdef CONTENDER
        e = find_row(a->patch, SCROLL_ROWS, k);
#else
        for (uint32_t z = 0; a->patch && z < a->patch->scroll_count; z++)
            if (a->patch->scrolls[z].node == k)
                e = a->patch->scrolls + z;
#endif
        assert((e != NULL) == o->has_scroll && (!e || (e->x == o->x && e->y == o->y)));
    }
}
int main(int argc, char **argv)
{
    uint32_t state = argc > 1 ? strtoul(argv[1], 0, 0) : 43;
    struct gb_scene_image img = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&img, &sc, &s, N);
    if (argc > 2)
        s.work_limit = strtoull(argv[2], 0, 0);
    img.base_style.opacity = .875f;
    struct observed current[N] = {}, history[VERSIONS][N] = {};
    struct asset held[VERSIONS] = {};
    for (unsigned i = 0; i < N; i++) {
        current[i].revision = 1;
        current[i].bg = 0x1234321;
    }
    unsigned char wire[131072];
    struct gb_render_patch_op ops[MAXOPS];
    struct gb_visual_style style[STYLES];
    for (unsigned i = 0; i < STYLES; i++) {
        style[i] = gb_visual_style_default();
        style[i].opacity = (i + 1) * 0.125f;
    }
    for (unsigned step = 0; step < STEPS; step++) {
        unsigned slot = step % VERSIONS;
        if (held[slot].patch)
            patch_state_release(held[slot].patch);
        held[slot] = sc.active;
        patch_state_acquire(held[slot].patch);
        memcpy(history[slot], current, sizeof current);
        unsigned count = 1 + rng(&state) % MAXOPS;
        for (unsigned i = 0; i < count; i++) {
            unsigned k = (step % 3 == 0 ? rng(&state) % 5 : rng(&state) % N);
            unsigned kind = rng(&state) % 5;
            struct observed *o = &current[k];
            if (kind == 0) {
                unsigned t = rng(&state) % TEXTS;
                ops[i] = (struct gb_render_patch_op){
                    .kind = GB_PATCH_TEXT,
                    .node = k,
                    .text = {(const uint8_t *)words[t], strlen(words[t])}};
                if (t != o->text)
                    o->revision = sc.admitted + 1;
                o->text = t;
            } else if (kind == 4) {
                unsigned x = rng(&state) % 901, y = rng(&state) % 997;
                ops[i] = (struct gb_render_patch_op){
                    .kind = GB_PATCH_SCROLL, .node = k, .scroll = {x, y}};
                o->has_scroll = true;
                o->x = x;
                o->y = y;
            } else {
                o->bg = rng(&state);
                if (kind == 2) {
                    unsigned st = rng(&state) % STYLES;
                    o->style = st + 2;
                    ops[i] = (struct gb_render_patch_op){
                        .kind = GB_PATCH_VISUAL,
                        .node = k,
                        .param = o->bg,
                        .visual = {(const uint8_t *)&style[st], sizeof style[st]}};
                } else {
                    ops[i] = (struct gb_render_patch_op){
                        .kind = GB_PATCH_BG,
                        .node = k,
                        .param = o->bg,
                        .flags = kind == 3 ? GB_PATCH_BG_CLEAR_VISUAL : 0};
                    if (kind == 3)
                        o->style = 1;
                }
            }
        }
        assert(!submit(&s, &sc, wire, sizeof wire, ops, count, NULL));
        memset(wire, 0xcd, sizeof wire);
        eq(&sc.active, current);
        for (unsigned j = 0; j < VERSIONS; j++)
            if (held[j].image)
                eq(&held[j], history[j]);
        if (step % 4 == 1)
            sc.dirty_text_count = 0;
    }
    for (unsigned i = 0; i < VERSIONS; i++)
        patch_state_release(held[i].patch);
    free_fixture(&img, &sc, &s);
    puts("140 mutable-packet wire rounds, 137 nodes, four immutable snapshots and independent "
         "per-node oracle passed");
}
