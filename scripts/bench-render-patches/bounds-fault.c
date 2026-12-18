#include "fixture.h"
static struct gb_render_patch_op back(uint64_t key, unsigned color)
{
    return (struct gb_render_patch_op){.kind = GB_PATCH_BG, .node = key, .param = color};
}
static struct gb_render_patch_op text_(uint64_t key, const char *v)
{
    return (struct gb_render_patch_op){
        .kind = GB_PATCH_TEXT, .node = key, .text = {(const uint8_t *)v, strlen(v)}};
}
static struct gb_render_patch_op style_(uint64_t key, const struct gb_visual_style *v)
{
    return (struct gb_render_patch_op){
        .kind = GB_PATCH_VISUAL, .node = key, .visual = {(const uint8_t *)v, sizeof(*v)}};
}
static void repro_faults(void)
{
    size_t failures = 0, successes = 0;
    enum { N = 132 };
    for (size_t fault = 0; fault < 25; fault++) {
        struct gb_scene_image im = {};
        struct scene sc = {};
        struct gb_render_service s = {};
        init_fixture(&im, &sc, &s, 256);
        unsigned char wire[50000];
        struct gb_render_patch_op one = text_(22, "prior"), ops[N];
        assert(!submit(&s, &sc, wire, sizeof wire, &one, 1, NULL));
        for (unsigned i = 0; i < N; i++)
            ops[i] = i % 3 == 0 ? back((i * 17) % 241, i)
                                : text_((i * 73) % 233, "separate staged payload");
        struct asset held = sc.active;
        patch_state_acquire(held.patch);
        size_t old = s.scene_used, alloc = live_alloc_bytes;
        size_t initial = allocation_attempts;
        fail_on = initial + fault;
        int e = submit(&s, &sc, wire, sizeof wire, ops, N, NULL);
        fail_on = SIZE_MAX;
        if (e) {
            failures++;
            assert(e == -ENOMEM && sc.admitted == 2 && sc.active.patch == held.patch &&
                   s.scene_used == old && live_alloc_bytes == alloc);
            assert(asset_text(&held, 22)->text.data[0] == 'p' && sc.dirty_text_count == 1);
            assert(!submit(&s, &sc, wire, sizeof wire, ops, N, NULL));
        } else
            successes++;
        assert(sc.admitted == 3 && asset_text(&held, 22)->text.data[0] == 'p');
        patch_state_release(held.patch);
        free_fixture(&im, &sc, &s);
        assert(!live_alloc_bytes);
    }
    assert(failures > 4 && successes > 0);
    printf("25 allocator positions, %zu atomic ENOMEM failures with clean retry, %zu successes "
           "including optional-index fallback\n",
           failures, successes);
}
static void budget_zero(void)
{
    enum { N = 117 };
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, 20000);
    unsigned char wire[8192];
    struct gb_render_patch_op ops[N];
    for (unsigned n = 0; n < N; n++)
        ops[n] = back((n * 191u) % 19997, n);
    s.scene_limit = s.work_limit = 0;
    size_t calls = allocation_attempts;
    uint64_t node = UINT64_MAX;
    assert(submit(&s, &sc, wire, sizeof wire, ops, N, &node) == -ENOSPC &&
           allocation_attempts == calls && !sc.active.patch && !s.scene_used);
    ops[19] = text_(455, "\xff");
    ops[21] = text_(455, "later");
    assert(submit(&s, &sc, wire, sizeof wire, ops, N, &node) == -EILSEQ && node == 455 &&
           allocation_attempts == calls);
    ops[19] = back(655, 17);
    s.scene_limit = SIZE_MAX;
    assert(!submit(&s, &sc, wire, sizeof wire, ops, N, NULL));
    assert(asset_background(&sc.active, 655) == 17 &&
           asset_text(&sc.active, 455)->text.length == 5);
    free_fixture(&im, &sc, &s);
    assert(!live_alloc_bytes);
    puts("117 unordered operations at zero workspace, no dynamic allocation before zero-scene "
         "rejection, exact malformed origin and retry passed");
}
static void shared_segments(void)
{
    enum { N = 80 };
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, 20000);
    unsigned char wire[16384];
    struct gb_render_patch_op ops[N];
    for (unsigned i = 0; i < N; i++)
        ops[i] = back(i * 131, 10 + i);
    s.scene_limit = sizeof(struct patch_state) + N * sizeof(struct packed_visual);
    s.work_limit = 0;
    assert(!submit(&s, &sc, wire, sizeof wire, ops, N, NULL));
    struct asset held = sc.active;
    patch_state_acquire(held.patch);
    size_t first = s.scene_used;
    assert(held.patch->owned_mask == (1u << VISUAL_ROWS));
    struct gb_render_patch_op scroll = {.kind = GB_PATCH_SCROLL, .node = 6, .scroll = {3, 4}};
    s.scene_limit = first + sizeof(struct patch_state) + sizeof(struct patch_scroll_entry) - 1;
    assert(submit(&s, &sc, wire, sizeof wire, &scroll, 1, NULL) == -ENOSPC &&
           sc.active.patch == held.patch);
    s.scene_limit++;
    assert(!submit(&s, &sc, wire, sizeof wire, &scroll, 1, NULL));
    assert(sc.active.patch->domains[VISUAL_ROWS].owner == held.patch &&
           sc.active.patch->owned_mask == (1u << SCROLL_ROWS));
    struct asset mid = sc.active;
    patch_state_acquire(mid.patch);
    patch_state_release(held.patch);
    size_t prev = s.scene_used;
    s.scene_limit += sizeof(struct patch_state) + sizeof(struct packed_visual) * N;
    struct gb_render_patch_op bg = back(131, 92);
    assert(!submit(&s, &sc, wire, sizeof wire, &bg, 1, NULL));
    assert(asset_background(&sc.active, 131) == 92 && asset_background(&mid, 131) == 11);
    assert(sc.active.patch->domains[SCROLL_ROWS].owner == mid.patch);
    patch_state_release(mid.patch);
    assert(s.scene_used < prev + sizeof(struct patch_state) + N * sizeof(struct packed_visual));
    free_fixture(&im, &sc, &s);
    assert(!live_alloc_bytes);
    puts("retained compact origins, cross-domain borrowing without root chains, intermediary "
         "retirement and final reclamation passed");
}
static void transitions(void)
{
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, 4);
    s.work_limit = 0;
    uint32_t *ids = (void *)im.input.sources;
    ids[1] = ids[2] = 52;
    struct gb_visual_style st[4];
    for (unsigned i = 0; i < 4; i++) {
        st[i] = gb_visual_style_default();
        st[i].opacity = .15f + i * .2f;
    }
    unsigned char wire[4096];
    struct gb_render_patch_op a[] = {style_(1, st), style_(2, st + 1)};
    assert(!submit(&s, &sc, wire, sizeof wire, a, 2, NULL));
    for (unsigned i = 2; i < 4; i++) {
        st[i].transition_duration_ns = 1000;
        st[i].transition_mask = GB_TRANS_OPACITY;
        st[i].transition_easing = 0;
    }
    struct gb_render_patch_op b[] = {style_(2, st + 3), style_(1, st + 2)};
    s.now_ns = 100;
    assert(!submit(&s, &sc, wire, sizeof wire, b, 2, NULL));
    assert(sc.trans_count == 1 && sc.transitions[0].source_id == 52 &&
           sc.transitions[0].from.opacity == st[1].opacity &&
           sc.transitions[0].to.opacity == st[3].opacity);
    /* A still-active source is the original interpolation for every target sharing it, including
     * the second target after the first replacement modified that same transition slot. */
    s.now_ns = 517;
    struct gb_visual_style expected;
    eval_transition_style(sc.transitions, s.now_ns, &expected);
    st[2].opacity = .11f;
    st[3].opacity = .94f;
    assert(!submit(&s, &sc, wire, sizeof wire, b, 2, NULL));
    assert(sc.trans_count == 1 && sc.transitions[0].from.opacity == expected.opacity &&
           sc.transitions[0].to.opacity == st[3].opacity);
    s.now_ns = 2200;
    struct gb_render_patch_op plain = back(0, 123);
    assert(!submit(&s, &sc, wire, sizeof wire, &plain, 1, NULL));
    assert(!sc.trans_count);
    discard_transitions(&s, &sc);
    free_fixture(&im, &sc, &s);
    assert(!live_alloc_bytes);
    puts("fresh, active, repeated-source and expired transitions matched the immutable original "
         "source at zero workspace");
}
static void wide_keys(void)
{
    struct gb_scene_image im = {};
    struct scene sc = {};
    struct gb_render_service s = {};
    init_fixture(&im, &sc, &s, 1);
    const uint64_t keys[] = {UINT64_MAX - 1,
                             UINT64_C(0x10000003f),
                             0,
                             UINT64_C(0x8000000000000000),
                             UINT64_C(0x100000040),
                             63,
                             64,
                             UINT64_MAX - 2};
    struct incoming refs[8];
    uint8_t wire[1024] = {};
    uint32_t off = GB_RENDER_PATCH_BYTES;
    for (unsigned i = 0; i < 8; i++) {
        struct gb_render_patch_op op = back(keys[i], i + 10);
        uint32_t bytes = 0;
        assert(!gb_render_patch_op_write(wire + off, sizeof(wire) - off, &op, &bytes));
        refs[i] = (struct incoming){op.node, off};
        off += bytes;
    }
    struct gb_render_patch_header hdr = {
        .scene = 1, .revision = 2, .base_revision = 1, .total_length = off, .op_count = 8};
    assert(!gb_render_patch_header_write(wire, &hdr) && !gb_render_patch_validate(wire, off, &hdr));
    struct overlay_packet packet = {.bytes = wire,
                                    .length = off,
                                    .refs = {[VISUAL_ROWS] = refs},
                                    .counts = {[VISUAL_ROWS] = 8},
                                    .text_shift = GB_OVERLAY_SHIFT};
    order_refs(refs, 8, SIZE_MAX);
    size_t dirty = 0, added = 0, credit = 0;
    struct patch_state *patch = nullptr;
    assert(!plan_and_stage(&s, nullptr, &packet, &im, 2, &dirty, 0, &patch, &added, &credit));
    sc.active.patch = patch;
    s.scene_used += added;
    for (unsigned i = 0; i < 8; i++)
        assert(asset_background(&sc.active, keys[i]) == i + 10);
    assert(asset_background(&sc.active, UINT64_MAX) == 0x1234321 &&
           asset_background(&sc.active, UINT64_C(0x100000041)) == 0x1234321);
    free_fixture(&im, &sc, &s);
    assert(!live_alloc_bytes);
    puts("independent 64-bit node windows, set bits across 63/64 and 2^32, near-UINT64_MAX misses "
         "passed");
}

static void style_payload(void)
{
    struct gb_scene_image image = {};
    struct scene scene = {};
    struct gb_render_service service = {};
    init_fixture(&image, &scene, &service, 4);
    struct gb_visual_style desired = gb_visual_style_default();
    desired.opacity = .375f;
    desired.flags = 0xff;
    desired.marquee_speed = 23.5f;
    desired.gradient_angle_rad = 1.75f;
    desired.gradient_count = GB_MAX_GRADIENT_STOPS;
    desired.shadow_count = GB_MAX_BOX_SHADOWS;
    for (unsigned i = 0; i < GB_MAX_GRADIENT_STOPS; i++)
        desired.gradient_stops[i] = (struct gb_gradient_stop){
            .color = {(float)i, .4f, .2f, 1}, .offset = (float)i / (GB_MAX_GRADIENT_STOPS - 1)};
    for (unsigned i = 0; i < GB_MAX_BOX_SHADOWS; i++) {
        desired.shadows[i] = (struct gb_box_shadow_spec){.offset_x = (float)i + .5f,
                                                         .offset_y = -(float)i,
                                                         .blur_radius = 3.25f,
                                                         .spread = 1.5f,
                                                         .color = {.2f, .4f, (float)i, .8f},
                                                         .inset = i % 2};
        desired.border_radius[i] = i + .125f;
        desired.border_width[i] = i + .25f;
        desired.border_color[i] = (struct gb_linear_color){.25f, .5f, .75f, 1};
    }
    assert(!gb_visual_style_validate(&desired));
    struct gb_visual_style producer = desired;
    alignas(struct gb_visual_style) uint8_t packet[2049];
    uint8_t *wire = packet + 1;
    struct gb_render_patch_op op = style_(2, &producer);
    service.scene_limit =
        sizeof(struct patch_state) + sizeof(struct packed_visual) + sizeof(desired);
    assert(!submit(&service, &scene, wire, sizeof(packet) - 1, &op, 1, NULL));
    struct asset held = scene.active;
    patch_state_acquire(held.patch);
    memset(&producer, 0xcd, sizeof producer);
    memset(wire, 0xab, sizeof(packet) - 1);
    assert(!memcmp(asset_visual(&held, 2), &desired, sizeof desired) &&
           held.marquee_candidates == 1);
    service.scene_limit = SIZE_MAX;
    producer = desired;
    producer.opacity = .625f;
    op = style_(2, &producer);
    assert(!submit(&service, &scene, wire, sizeof(packet) - 1, &op, 1, nullptr));
    assert(!is_packed(scene.active.patch, VISUAL_ROWS) &&
           !memcmp(asset_visual(&scene.active, 2), &producer, sizeof producer));
    memset(&producer, 0xad, sizeof producer);
    memset(wire, 0xbc, sizeof(packet) - 1);
    assert(asset_visual(&scene.active, 2)->opacity == .625f &&
           !memcmp(asset_visual(&held, 2), &desired, sizeof desired));

    struct gb_render_patch_op clear = {
        .kind = GB_PATCH_BG, .node = 2, .flags = GB_PATCH_BG_CLEAR_VISUAL};
    assert(!submit(&service, &scene, wire, sizeof(packet) - 1, &clear, 1, NULL));
    assert(!asset_visual(&scene.active, 2) && !scene.active.marquee_candidates &&
           !memcmp(asset_visual(&held, 2), &desired, sizeof desired));
    patch_state_release(held.patch);
    free_fixture(&image, &scene, &service);
    assert(!live_alloc_bytes);
    puts("misaligned wire, packed and ranked ownership, all 544 style bytes, gradients, shadows, "
         "marquee, retained input overwrite and clear "
         "passed");
}

int main(void)
{
    style_payload();
    wide_keys();
    budget_zero();
    repro_faults();
    shared_segments();
    transitions();
}
