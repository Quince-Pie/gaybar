#ifndef GAYBAR_SCENE_IMAGE_H
#define GAYBAR_SCENE_IMAGE_H
#include "layout_input.h"
#include "paint.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_scene_image;

enum gb_semantic_role : uint32_t {
    GB_ROLE_NONE = 0,
    GB_ROLE_BAR = 1,
    GB_ROLE_GROUP = 2,
    GB_ROLE_BUTTON = 3,
    GB_ROLE_LABEL = 4,
    GB_ROLE_IMAGE = 5,
    GB_ROLE_LIST = 6,
    GB_ROLE_LISTITEM = 7,
    GB_ROLE_METER = 8,
    GB_ROLE_PROGRESSBAR = 9,
    GB_ROLE_SCROLLAREA = 10,
    GB_ROLE_STATUS = 11,
    GB_ROLE_TAB = 12,
    GB_ROLE_TABLIST = 13,
    GB_ROLE_TEXTBOX = 14,
    GB_ROLE_TOOLBAR = 15,
    GB_ROLE_TOOLTIP = 16,
    GB_ROLE_WIDGET = 17,
    GB_ROLE_COUNT
};

struct gb_semantic_node {
    uint64_t node;
    enum gb_semantic_role role;
    struct gb_bytes accessibility_id;
    struct gb_bytes label;
};

struct gb_scene_pixel_reference {
    uint64_t resource; /* Zero with representation zero is explicit absence. */
    uint32_t representation;
};
struct gb_scene_image_item {
    uint64_t identity, font;
    struct gb_bytes text;
    uint32_t background;
    struct gb_scene_pixel_reference pixels;
    const struct gb_visual_style *visual;
    struct gb_bytes provider_subtree;
    struct gb_semantic_node semantic;
};
struct gb_scene_follower {
    uint64_t box, target, identity; /* Target is a box index or UINT64_MAX for detached. */
};
struct gb_scene_image_source {
    struct gb_layout_input layout;
    uint64_t boxes, fonts;
    const void *owner;
    const struct gb_text_style *(*font)(const void *owner, uint64_t index);
    int (*item)(const void *owner, uint64_t node, uint64_t source,
                struct gb_scene_image_item *item);
    bool hit_test, omit_materials;
    struct gb_bytes surface_elements;
    const void *follower_owner;
    int (*follower)(const void *owner, uint32_t ordinal, struct gb_scene_follower *binding);
};
struct gb_scene_image_error {
    int error;
    uint64_t node, offset; /* UINT64_MAX when no particular node/byte is known. */
};
int gb_scene_image_prepare(int *fd, const struct gb_scene_image_source *source, uint64_t scene,
                           uint64_t revision, size_t budget, struct gb_scene_image_error *error);
int gb_scene_image_map(struct gb_scene_image **out, int fd, size_t budget,
                       struct gb_scene_image_error *error);
uint64_t gb_scene_image_pixel_count(const struct gb_scene_image *image);
int gb_scene_image_pixel_reference(const struct gb_scene_image *image, uint64_t index,
                                   struct gb_scene_pixel_reference *out);
int gb_scene_image_bind_pixel(struct gb_scene_image *image, uint64_t index,
                              struct gb_pixel_asset *asset);
void gb_scene_image_acquire(struct gb_scene_image *image);
void gb_scene_image_release(struct gb_scene_image *image);
size_t gb_scene_image_allocation(const struct gb_scene_image *image);
uint64_t gb_scene_image_id(const struct gb_scene_image *image);
uint32_t gb_scene_image_followers(const struct gb_scene_image *image);
struct gb_scene_follower gb_scene_image_follower(const struct gb_scene_image *image,
                                                 uint32_t ordinal);
uint64_t gb_scene_image_marquee_nodes(const struct gb_scene_image *image);
uint64_t gb_scene_image_revision(const struct gb_scene_image *image);
const struct gb_layout_input *gb_scene_image_layout(const struct gb_scene_image *image);
struct gb_paint_source gb_scene_image_paint(struct gb_scene_image *image);
struct gb_bytes gb_scene_image_surface_elements(const struct gb_scene_image *image);
const struct gb_text_run *gb_scene_image_text(const struct gb_scene_image *image, uint64_t node);
const struct gb_image_run *gb_scene_image_pixels(const struct gb_scene_image *image, uint64_t node);
uint32_t gb_scene_image_background(const struct gb_scene_image *image, uint64_t node);
const struct gb_visual_style *gb_scene_image_visual(const struct gb_scene_image *image,
                                                    uint64_t node);
struct gb_bytes gb_scene_image_provider(const struct gb_scene_image *image, uint64_t node);
uint64_t gb_scene_image_provider_id(const struct gb_scene_image *image, uint64_t node);
uint64_t gb_scene_image_semantic_count(const struct gb_scene_image *image);
int gb_scene_image_semantic_at(const struct gb_scene_image *image, uint64_t index,
                               struct gb_semantic_node *out);
struct gb_scene_paint_override {
    struct gb_scene_image *image;
    const uint32_t *backgrounds;
    const struct gb_visual_style *visuals;
    const double *marquee_offsets;
    const double *marquee_cycles;
    const uint8_t *box_override_mask;
    const struct gb_layout_log_box *box_override_sp120;
    const struct gb_layout_phys_box *box_override_phys;
};
struct gb_paint_source gb_scene_image_paint_override(struct gb_scene_paint_override *ovr);
void gb_scene_image_rebind_paint(struct gb_paint_frame *frame, struct gb_scene_image *image);
#ifdef __cplusplus
}
#endif
#endif
