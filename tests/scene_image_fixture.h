#ifndef GAYBAR_TEST_SCENE_IMAGE_FIXTURE_H
#define GAYBAR_TEST_SCENE_IMAGE_FIXTURE_H
#define GB_PAINT_FIXTURE_LAYOUT_ONLY
#include "paint_fixture.h"
#undef GB_PAINT_FIXTURE_LAYOUT_ONLY
#include "scene/image.h"

struct scene_content {
    struct gb_text_style fonts[2];
    struct gb_bytes texts[3];
    uint64_t identities[3];
    uint32_t backgrounds[5];
};
static inline const struct gb_text_style *scene_font(const void *owner, uint64_t index)
{
    const struct scene_content *content = (const struct scene_content *)owner;
    return index < 2 ? &content->fonts[index] : nullptr;
}
static inline int scene_item(const void *owner, uint64_t node, uint64_t source,
                             struct gb_scene_image_item *item)
{
    (void)source;
    const struct scene_content *content = (const struct scene_content *)owner;
    CHECK(node < 5);
    memset(item, 0, sizeof(*item));
    item->background = content->backgrounds[node];
    if (node >= 2) {
        item->identity = content->identities[node - 2];
        item->font = node % 2;
        item->text = content->texts[node - 2];
    }
    return 0;
}
static inline struct scene_content make_scene_content(void)
{
    static const uint64_t init_ids[3] = {UINT64_MAX, 1, UINT64_C(1) << 63};
    static const uint32_t init_bg[5] = {0xff101010, 0, 0xffff0000, 0xff00ff00, 0xff0000ff};
    struct scene_content content;
    memset(&content, 0, sizeof(content));
    content.texts[0].data = (const uint8_t *)"CPU 20%";
    content.texts[0].length = 7;
    content.texts[1].data = (const uint8_t *)"Memory";
    content.texts[1].length = 6;
    content.texts[2].data = (const uint8_t *)"Title";
    content.texts[2].length = 5;
    memcpy(content.identities, init_ids, sizeof(init_ids));
    memcpy(content.backgrounds, init_bg, sizeof(init_bg));
    content.fonts[0] = content.fonts[1] = gb_text_style_default();
    content.fonts[0].size = 12;
    content.fonts[1].size = 18;
    return content;
}
#ifndef __cplusplus
static inline struct scene_content scene_content(void)
{
    return make_scene_content();
}
#endif
static inline struct gb_scene_image_source scene_source(struct gb_geometry_frame *geometry,
                                                        struct scene_content *content)
{
    struct gb_scene_image_source src;
    memset(&src, 0, sizeof(src));
    src.layout = *gb_geometry_frame_input(geometry);
    src.boxes = 5;
    src.fonts = 2;
    src.owner = content;
    src.font = scene_font;
    src.item = scene_item;
    return src;
}
#endif
