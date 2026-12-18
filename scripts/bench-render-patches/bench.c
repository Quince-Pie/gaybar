#include "fixture.h"
#include <inttypes.h>
/* Consumers match active-ID lookups and explicitly held old paint owners. */
static uint64_t clock_ns(void)
{
#ifdef GSP_TRACE_ALLOC
    return 0;
#else
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        abort();
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
#endif
}
static uint32_t random_next(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s;
}
static volatile uint64_t sink;
static uint64_t read_asset(const struct asset *a, unsigned n)
{
#ifdef GSP_FRAME_ITEM
    const struct frame_paint_ctx ctx = {.asset = (struct asset *)a};
    struct gb_paint_item item;
    assert(!frame_paint_item(&ctx, n, n, &item));
    return item.background + (item.text && item.text->text.length ? item.text->text.data[0] : 0) +
           (uint32_t)(item.visual ? item.visual->opacity * 16 : 0);
#else
    uint64_t version = 0;
    const struct gb_text_run *t = asset_text_version(a, n, &version);
    const struct gb_visual_style *v = asset_visual(a, n);
    return version + asset_background(a, n) + (t->text.length ? t->text.data[0] : 0) +
           (uint32_t)(v ? v->opacity * 16 : 0);
#endif
}
static void setup(struct gb_render_service *s, struct scene *sc, unsigned char *wire, uint32_t cap,
                  unsigned keys, unsigned spacing, unsigned len, bool visual_only)
{
    char *text = malloc(len + 1);
    memset(text, 't', len);
    text[len] = 0;
    struct gb_render_patch_op batch[96] = {};
    struct gb_visual_style visual = gb_visual_style_default();
    visual.opacity = .875f;
    for (unsigned begin = 0; begin < keys; begin += 32) {
        unsigned en = keys - begin > 32 ? 32 : keys - begin;
        unsigned j = 0;
        for (unsigned i = begin; i < begin + en; i++) {
            uint32_t node = i * spacing;
            batch[j++] = (struct gb_render_patch_op){
                .kind = GB_PATCH_TEXT, .node = node, .text = {(uint8_t *)text, len}};
            batch[j++] =
                !visual_only && i % 16
                    ? (struct gb_render_patch_op){.kind = GB_PATCH_BG, .node = node, .param = i}
                    : (struct gb_render_patch_op){
                          .kind = GB_PATCH_VISUAL,
                          .node = node,
                          .param = i,
                          .visual = {(const uint8_t *)&visual, sizeof visual}};
            batch[j++] = (struct gb_render_patch_op){
                .kind = GB_PATCH_SCROLL, .node = node, .scroll = {2, 3}};
        }
        assert(!submit(s, sc, wire, cap, batch, j, NULL));
        sc->dirty_text_count = 0; /* A frame drained accumulated dirty nodes. */
    }
    free(text);
}
int main(int narg, char **argv)
{
    if (narg != 11) {
        fprintf(stderr, "usage: %s KEYS SPACING OPS LENGTH REPS SEED PATTERN READS HOLD SCAN\n",
                argv[0]);
        return 2;
    }
    unsigned keys = strtoul(argv[1], 0, 0), spacing = strtoul(argv[2], 0, 0),
             count = strtoul(argv[3], 0, 0), len = strtoul(argv[4], 0, 0),
             reps = strtoul(argv[5], 0, 0), seed = strtoul(argv[6], 0, 0),
             reads = strtoul(argv[8], 0, 0);
    bool hold = strtoul(argv[9], 0, 0);
    const char *pattern = argv[7];
    assert(keys && spacing && count && len && reps && keys * spacing / spacing == keys &&
           len <= 4096);
    uint32_t cap = sizeof(struct gb_visual_style) * count + len * count + count * 32 + 262144;
    unsigned char *wire = malloc(cap);
    char *a = malloc(len), *b = malloc(len);
    memset(a, 'A', len);
    memset(b, 'B', len);
    struct gb_render_patch_op *ops = calloc(count, sizeof *ops);
    struct gb_visual_style visual = gb_visual_style_default();
    visual.opacity = .875f;
    struct gb_scene_image img = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&img, &sc, &s, keys * spacing + 1);
    bool visual_only = getenv("GSP_FULL_STYLES") != NULL;
    setup(&s, &sc, wire, cap, keys, spacing, len, visual_only);
    size_t prior = s.scene_used;
    for (unsigned rep = 0; rep < reps + 6; rep++) {
        unsigned first = random_next(&seed) % keys;
        for (unsigned i = 0; i < count; i++) {
            unsigned id = !strcmp(pattern, "sorted")      ? (i * keys / count)
                          : !strcmp(pattern, "duplicate") ? (first + (i % 4)) % keys
                          : !strcmp(pattern, "cluster")   ? (first + i) % keys
                                                          : random_next(&seed) % keys;
            unsigned node = id * spacing;
            unsigned kind = visual_only ? 2 : !strcmp(pattern, "singletext") ? 0 : i % 5;
            if (kind == 0)
                ops[i] = (struct gb_render_patch_op){.kind = GB_PATCH_TEXT,
                                                     .node = node,
                                                     .text = {(uint8_t *)(rep % 2 ? b : a), len}};
            else if (kind == 1)
                ops[i] = (struct gb_render_patch_op){
                    .kind = GB_PATCH_BG, .node = node, .param = rep + i};
            else if (kind == 2)
                ops[i] = (struct gb_render_patch_op){
                    .kind = GB_PATCH_VISUAL,
                    .node = node,
                    .param = rep + i,
                    .visual = {(const uint8_t *)&visual, sizeof visual}};
            else if (kind == 3)
                ops[i] = (struct gb_render_patch_op){.kind = GB_PATCH_BG,
                                                     .node = node,
                                                     .param = rep + i,
                                                     .flags = GB_PATCH_BG_CLEAR_VISUAL};
            else
                ops[i] = (struct gb_render_patch_op){
                    .kind = GB_PATCH_SCROLL, .node = node, .scroll = {rep % 120, i}};
        }
        /* The transport's GSP2 bytes already exist at the point the renderer is invoked. */
        uint32_t off = GB_RENDER_PATCH_BYTES;
        for (unsigned i = 0; i < count; i++) {
            uint32_t bytes = 0;
            assert(!gb_render_patch_op_write(wire + off, cap - off, &ops[i], &bytes));
            off += bytes;
        }
        struct gb_render_patch_header h = {.scene = 1,
                                           .revision = sc.admitted + 1,
                                           .base_revision = sc.admitted,
                                           .total_length = off,
                                           .op_count = count};
        assert(!gb_render_patch_header_write(wire, &h));
        struct asset held = sc.active;
        if (hold)
            patch_state_acquire(held.patch);
#ifdef GSP_TRACE_ALLOC
        size_t live_before = live_alloc_bytes;
        patch_peak_bytes = live_before;
        patch_alloc_calls = 0;
#endif
        uint64_t begin = clock_ns();
        assert(!gb_render_patch_validate(wire, off, &h));
        struct gb_render_result rr = {.scene = 1, .revision = h.revision};
        int err = patch_scene(&s, &sc, wire, off, &h, &rr);
        assert(!err);
        uint64_t admitted = clock_ns();
        uint64_t acc = 0;
        for (unsigned i = 0; i < reads; i++) {
            unsigned nd =
                (!strcmp(argv[10], "sequential") ? i % keys : (random_next(&seed) % keys)) *
                spacing;
            acc += read_asset(&sc.active, nd) + read_asset(hold ? &held : &sc.active, nd);
        }
        uint64_t scan = clock_ns();
        size_t peak = s.scene_used;
        if (hold)
            patch_state_release(held.patch);
        sc.dirty_text_count = 0;
        uint64_t done = clock_ns();
        sink += acc;
#ifdef GSP_TRACE_ALLOC
        if (rep >= 6)
            fprintf(stderr, "request %zu %zu %zu\n", live_before, patch_peak_bytes,
                    patch_alloc_calls);
#endif
        if (rep >= 6)
            printf("%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,%zu,%zu,%" PRIu64 "\n", rep - 6,
                   admitted - begin, scan - admitted, done - begin, prior, s.scene_used, peak, acc);
    }
    FILE *status = fopen("/proc/self/status", "r");
    assert(status);
    char line[160];
    unsigned long hwm = 0;
    while (fgets(line, sizeof line, status))
        if (sscanf(line, "VmHWM: %lu kB", &hwm) == 1)
            break;
    fclose(status);
    fprintf(stderr, "maxrss_kib %lu\n", hwm);
    free_fixture(&img, &sc, &s);
    free(wire);
    free(ops);
    free(a);
    free(b);
}
