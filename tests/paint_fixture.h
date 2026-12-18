#ifndef GAYBAR_TEST_PAINT_FIXTURE_H
#define GAYBAR_TEST_PAINT_FIXTURE_H
#include "render/text.h"
#include "scene/paint.h"
#include "support.h"
#include <stdlib.h>
#include <string.h>

struct paint_layout {
    unsigned references;
    struct gb_box_style styles[5];
    uint32_t indexes[5], parents[5], arities[5], extents[5];
    uint32_t offsets[6], children[4];
    uint8_t kinds[5];
};
static inline const struct gb_box_style *paint_style(const void *owner, uint64_t profile)
{
    const struct paint_layout *layout = (const struct paint_layout *)owner;
    return profile < 5 ? &layout->styles[profile] : nullptr;
}
static inline void layout_acquire(void *owner)
{
    ++((struct paint_layout *)owner)->references;
}
static inline void layout_release(void *owner)
{
    struct paint_layout *layout = (struct paint_layout *)owner;
    CHECK(layout->references);
    --layout->references;
}
static inline struct gb_geometry_frame *paint_geometry_variant(struct paint_layout *layout,
                                                               unsigned variant)
{
    static const uint32_t init_indexes[5] = {0, 1, 2, 3, 4};
    static const uint32_t init_parents[5] = {0, 1, 1, 2, 4};
    static const uint32_t init_arities[5] = {2, 2, 0, 0, 0};
    static const uint32_t init_extents[5] = {5, 3, 1, 1, 1};
    static const uint32_t init_offsets[6] = {0, 2, 4, 4, 4, 4};
    static const uint32_t init_children[4] = {1, 4, 2, 3};
    static const uint8_t init_kinds[5] = {
        GB_VIEW_ROW, (uint8_t)((uint8_t)GB_VIEW_COLUMN | (uint8_t)GB_LAYOUT_DIRECT_CHILDREN),
        GB_VIEW_TEXT, GB_VIEW_TEXT, GB_VIEW_TEXT};
    memset(layout, 0, sizeof(*layout));
    memcpy(layout->indexes, init_indexes, sizeof(init_indexes));
    memcpy(layout->parents, init_parents, sizeof(init_parents));
    memcpy(layout->arities, init_arities, sizeof(init_arities));
    memcpy(layout->extents, init_extents, sizeof(init_extents));
    memcpy(layout->offsets, init_offsets, sizeof(init_offsets));
    memcpy(layout->children, init_children, sizeof(init_children));
    memcpy(layout->kinds, init_kinds, sizeof(init_kinds));
    const double sizes[5][2] = {{100, 40}, {40, 40}, {80, 20}, {80, 20}, {60, 40}};
    for (unsigned i = 0; i < 5; ++i) {
        layout->styles[i] = gb_box_style_default();
        layout->styles[i].lengths[GB_BOX_WIDTH] = sizes[i][0];
        layout->styles[i].lengths[GB_BOX_HEIGHT] = sizes[i][1];
        layout->styles[i].units &= ~UINT64_C(63);
        layout->styles[i].shrink = 0;
        layout->styles[i].align = GB_FLOW_START;
        layout->styles[i].overflow = i < 2 ? GB_BOX_CLIP : GB_BOX_VISIBLE;
    }
    if (variant == 12) {
        layout->styles[1].flags |= GB_BOX_GLASS;
        layout->styles[4].flags |= GB_BOX_GLASS | GB_BOX_GLASS_ROUNDED;
    }
    if (variant == 13)
        for (unsigned i = 0; i < 5; ++i)
            layout->styles[i].flags |= GB_BOX_GLASS;
    if (variant == 1) {
        layout->styles[0].lengths[GB_BOX_WIDTH] = 60;
        layout->styles[0].overflow = GB_BOX_ELIDE;
        layout->styles[1].flags |= GB_BOX_ELIDABLE;
        layout->styles[1].priority = -1;
        layout->styles[1].lengths[GB_BOX_MIN_WIDTH] = 40;
        layout->styles[1].units &= ~(UINT64_C(7) << (3 * GB_BOX_MIN_WIDTH));
        layout->styles[4].lengths[GB_BOX_MIN_WIDTH] = 60;
        layout->styles[4].units &= ~(UINT64_C(7) << (3 * GB_BOX_MIN_WIDTH));
    } else if (variant == 2)
        layout->styles[3].overflow = GB_BOX_ELLIPSIS;
    else if (variant == 3)
        layout->kinds[3] = GB_VIEW_IMAGE;
    if (variant == 5 || variant == 7)
        layout->styles[0].overflow = GB_BOX_VISIBLE;
    if (variant == 6 || variant == 7)
        layout->styles[0].lengths[GB_BOX_MARGIN_LEFT] = 0.4;
    if (variant == 8 || variant == 9) {
        layout->styles[0].overflow = GB_BOX_ELIDE;
        layout->styles[0].lengths[GB_BOX_PADDING_LEFT] = variant == 8 ? 5 : 7;
        for (unsigned i = 1; i <= 4; i += 3) {
            layout->styles[i].flags |= GB_BOX_ELIDABLE;
            layout->styles[i].lengths[GB_BOX_MIN_WIDTH] = 200;
            layout->styles[i].units &= ~(UINT64_C(7) << (3 * GB_BOX_MIN_WIDTH));
        }
    }
    struct gb_layout_input input;
    memset(&input, 0, sizeof(input));
    input.count = 5;
    input.sources = layout->indexes;
    input.parents = layout->parents;
    input.offsets = variant == 4 ? layout->offsets : layout->arities;
    input.children = variant == 4 ? layout->children : layout->extents;
    input.profiles = layout->indexes;
    input.kinds = layout->kinds;
    input.owner = layout;
    input.style = paint_style;
    input.acquire = layout_acquire;
    input.release = layout_release;
    input.implicit = variant != 4;
    struct gb_geometry_state *state = nullptr;
    CHECK(gb_geometry_state_create(&state, &input, 1 << 22) == 0 &&
          gb_geometry_begin(state, nullptr, 100, 40, GB_LAYOUT_SCALE_1X) == 0);
    for (;;) {
        struct gb_geometry_query query;
        int r = gb_geometry_progress(state, 10, &query);
        CHECK(r >= 0);
        if (r == 2)
            break;
        if (r == 1) {
            struct gb_geometry_measurement m;
            memset(&m, 0, sizeof(m));
            m.content[0].minimum = 8;
            m.content[0].preferred = 16;
            m.content[0].maximum = 16;
            m.content[1].minimum = 10;
            m.content[1].preferred = 10;
            m.content[1].maximum = 10;
            m.baseline[1] = 8;
            CHECK(gb_geometry_answer(state, &query, &m) == 0);
        }
    }
    struct gb_geometry_frame *frame = gb_geometry_snapshot(state);
    gb_geometry_state_destroy(&state);
    return frame;
}
static inline struct gb_geometry_frame *paint_geometry(struct paint_layout *layout)
{
    return paint_geometry_variant(layout, 0);
}
#ifndef GB_PAINT_FIXTURE_LAYOUT_ONLY
struct paint_content {
    unsigned references, calls;
    uint64_t fail;
    uint32_t backgrounds[5];
    uint8_t *storage;
    struct gb_text_run runs[5];
};
static inline void content_acquire(void *owner)
{
    ++((struct paint_content *)owner)->references;
}
static inline void content_release(void *owner)
{
    struct paint_content *content = (struct paint_content *)owner;
    CHECK(content->references);
    --content->references;
}
static inline int content_item(const void *owner, uint64_t node, uint64_t source,
                               struct gb_paint_item *item)
{
    struct paint_content *content = (struct paint_content *)owner;
    CHECK(node == source && node < 5 && content->references);
    ++content->calls;
    if (node == content->fail)
        return -EIO;
    memset(item, 0, sizeof(*item));
    item->background = content->backgrounds[node];
    item->text = node >= 2 ? &content->runs[node] : nullptr;
    return 0;
}
static inline struct gb_paint_source content_source(struct paint_content *content)
{
    struct gb_paint_source src;
    memset(&src, 0, sizeof(src));
    src.owner = content;
    src.acquire = content_acquire;
    src.release = content_release;
    src.item = content_item;
    return src;
}
static inline void content_init(struct paint_content *content, const char *text)
{
    static const uint32_t init_bg[5] = {0xff000000, 0, 0xffff0000, 0xff00ff00, 0xff0000ff};
    memset(content, 0, sizeof(*content));
    content->fail = UINT64_MAX;
    memcpy(content->backgrounds, init_bg, sizeof(init_bg));
    struct gb_text_style style = gb_text_style_default();
    style.size = 12;
    uint32_t prefix = 0;
    CHECK(gb_text_profile_size(&style, &prefix) == 0);
    uint32_t n = (uint32_t)strlen(text);
    uint8_t *bytes = (uint8_t *)malloc((size_t)prefix + n);
    CHECK(bytes && gb_text_profile_write(&style, bytes, prefix, &prefix) == 0);
    content->storage = bytes;
    memcpy(bytes + prefix, text, n);
    for (unsigned i = 2; i < 5; ++i) {
        content->runs[i].profile.data = bytes;
        content->runs[i].profile.length = prefix;
        content->runs[i].text.data = n ? bytes + prefix : nullptr;
        content->runs[i].text.length = n;
        content->runs[i].identity = i + 1;
    }
}
static inline void content_destroy(struct paint_content *content)
{
    CHECK(!content->references);
    free(content->storage);
}
#endif
#endif
