#ifndef GAYBAR_TEST_SCENE_PIXEL_FIXTURE_H
#define GAYBAR_TEST_SCENE_PIXEL_FIXTURE_H
#include "scene/image.h"
#include "support.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "worker/wire.h"
#ifdef __cplusplus
}
#endif
#include <string.h>

struct pixel_scene_content {
    struct gb_box_style styles[2];
    struct gb_scene_pixel_reference references[2];
};
static inline const struct gb_box_style *pixel_scene_style(const void *owner, uint64_t index)
{
    const struct pixel_scene_content *content = (const struct pixel_scene_content *)owner;
    return index < 2 ? &content->styles[index] : nullptr;
}
static inline int pixel_scene_item(const void *owner, uint64_t node, uint64_t source,
                                   struct gb_scene_image_item *out)
{
    const struct pixel_scene_content *content = (const struct pixel_scene_content *)owner;
    CHECK(node < 3 && source == (node ? 40 + node : 0));
    memset(out, 0, sizeof(*out));
    if (node)
        out->pixels = content->references[node - 1];
    return 0;
}
static inline struct gb_scene_image_source pixel_scene_source(struct pixel_scene_content *content)
{
    static const uint32_t sources[] = {0, 41, 42}, parents[] = {0, 1, 2}, arities[] = {2, 0, 0},
                          extents[] = {3, 1, 1}, profiles[] = {0, 1, 1};
    static const uint8_t kinds[] = {
        (uint8_t)((uint8_t)GB_VIEW_ROW | (uint8_t)GB_LAYOUT_DIRECT_CHILDREN), GB_VIEW_IMAGE,
        GB_VIEW_IMAGE};
    content->styles[0] = content->styles[1] = gb_box_style_default();
    content->styles[0].align = GB_FLOW_START;
    content->styles[1].lengths[GB_BOX_WIDTH] = 8;
    content->styles[1].lengths[GB_BOX_HEIGHT] = 8;
    content->styles[1].units &= ~UINT64_C(63);
    struct gb_scene_image_source src;
    memset(&src, 0, sizeof(src));
    src.layout.count = 3;
    src.layout.sources = sources;
    src.layout.parents = parents;
    src.layout.offsets = arities;
    src.layout.children = extents;
    src.layout.profiles = profiles;
    src.layout.kinds = kinds;
    src.layout.owner = content;
    src.layout.style = pixel_scene_style;
    src.layout.implicit = true;
    src.boxes = 2;
    src.owner = content;
    src.item = pixel_scene_item;
    return src;
}
static inline struct gb_pixel_asset *pixel_scene_asset(struct gb_pixel_pool *pool)
{
    uint8_t bytes[100] = {};
    gb_put_u32(bytes, GB_PIXELS_MAGIC);
    gb_put_u32(bytes + 4, GB_PIXELS_RGBA8);
    gb_put_u64(bytes + 8, sizeof(bytes));
    gb_put_u32(bytes + 16, 3);
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t *record = bytes + GB_PIXELS_HEADER + i * GB_PIXELS_RECORD;
        gb_put_u32(record, i == 2 ? 2 : 1);
        gb_put_u32(record + 4, 1);
        gb_put_u64(record + 8, 84 + i * 4);
        gb_put_u32(record + 16, i == 2 ? 5 : i);
        bytes[84 + i * 4 + i] = 255;
        bytes[84 + i * 4 + 3] = 255;
    }
    bytes[98] = bytes[99] = 255;
    struct gb_pixel_asset *upload = nullptr, *asset = nullptr;
    struct gb_bytes span = {bytes, sizeof(bytes)};
    CHECK(!gb_pixel_upload_begin(pool, sizeof(bytes), &upload) &&
          !gb_pixel_upload_append(upload, span) &&
          !gb_pixel_upload_finish(&upload, &asset, nullptr));
    return asset;
}
#endif
