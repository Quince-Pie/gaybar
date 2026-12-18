#ifndef GAYBAR_SCENE_PAINT_H
#define GAYBAR_SCENE_PAINT_H
#include "geometry.h"
#include "image/pixels.h"
#include "protocol/scale.h"
#include "protocol/value.h"
#include "render/text.h"
#ifdef __cplusplus
extern "C" {
#endif

#ifndef GAYBAR_LINEAR_COLOR_DEFINED
#define GAYBAR_LINEAR_COLOR_DEFINED
struct gb_linear_color {
    float r, g, b, a;
};
#endif

enum {
    GB_MAX_GRADIENT_STOPS = 8,
    GB_MAX_BOX_SHADOWS = 4,
    GB_PROVIDER_SUBTREE_MAGIC = 0x31505747u, /* GWP1 */
    GB_PROVIDER_SUBTREE_HEADER = 56u,
    GB_PROVIDER_SUBTREE_HAS_CARET = 1u
};

enum {
    GB_TRANS_BACKGROUND = 1u << 0,
    GB_TRANS_OPACITY = 1u << 1,
    GB_TRANS_BORDER_COLOR = 1u << 2,
    GB_TRANS_BORDER_RADIUS = 1u << 3,
    GB_TRANS_BOX_SHADOW = 1u << 4,
    GB_TRANS_FOREGROUND = 1u << 5,
    GB_TRANS_ALL = 0x3fu
};

enum gb_transition_easing : uint8_t {
    GB_EASE_DEFAULT = 0,
    GB_EASE_LINEAR = 1,
    GB_EASE_IN = 2,
    GB_EASE_OUT = 3,
    GB_EASE_IN_OUT = 4,
    GB_EASE_CUBIC_BEZIER = 5
};

enum {
    GB_VISUAL_HAS_BG_LINEAR = 1u << 0,
    GB_VISUAL_HAS_FG_LINEAR = 1u << 1,
    GB_VISUAL_HAS_DEC_LINEAR = 1u << 2,
    GB_VISUAL_HAS_GRADIENT = 1u << 3,
    GB_VISUAL_HAS_BORDER = 1u << 4,
    GB_VISUAL_HAS_RADIUS = 1u << 5,
    GB_VISUAL_HAS_SHADOW = 1u << 6,
    GB_VISUAL_HAS_MARQUEE = 1u << 7
};

struct gb_gradient_stop {
    struct gb_linear_color color;
    float offset;
    uint32_t pad;
};
static_assert(sizeof(struct gb_gradient_stop) == 24);

struct gb_box_shadow_spec {
    float offset_x, offset_y, blur_radius, spread;
    struct gb_linear_color color;
    uint32_t inset, pad;
};
static_assert(sizeof(struct gb_box_shadow_spec) == 40);

struct gb_visual_style {
    float opacity;
    float border_radius[4]; /* TL, TR, BR, BL in logical px >= 0 */
    float border_width[4];  /* top, right, bottom, left in logical px >= 0 */
    float gradient_angle_rad;
    uint32_t flags;
    uint8_t gradient_count;
    uint8_t shadow_count;
    uint8_t transition_easing;
    uint8_t pad0;
    uint32_t transition_mask;
    float marquee_speed; /* logical px/s; > 0 iff GB_VISUAL_HAS_MARQUEE */
    uint64_t transition_duration_ns;
    float transition_bezier[4];
    struct gb_linear_color background_linear;
    struct gb_linear_color foreground_linear;
    struct gb_linear_color decoration_linear;
    struct gb_linear_color border_color[4];
    struct gb_gradient_stop gradient_stops[GB_MAX_GRADIENT_STOPS];
    struct gb_box_shadow_spec shadows[GB_MAX_BOX_SHADOWS];
};
static_assert(sizeof(struct gb_visual_style) == 544);

struct gb_visual_style gb_visual_style_default(void);
bool gb_visual_style_is_plain(const struct gb_visual_style *style);
int gb_visual_style_validate(const struct gb_visual_style *style);

/* Pointer-free custom Wasm widget subtree format (GWP1).
 * Low 8 bits of `gb_provider_cmd.kind` select the opcode; bits 8..12 carry
 * optional rendering flags (monospace/bold/italic/underline/pixel-snap). */
enum gb_provider_cmd_kind : uint32_t {
    GB_PROV_CMD_RECT = 1,
    GB_PROV_CMD_LINE = 2,
    GB_PROV_CMD_TEXT = 3
};
enum : uint32_t {
    GB_PROV_CMD_KIND_MASK = 0xffu,
    GB_PROV_STYLE_MONO = 1u << 8,
    GB_PROV_STYLE_BOLD = 1u << 9,
    GB_PROV_STYLE_ITALIC = 1u << 10,
    GB_PROV_STYLE_UNDERLINE = 1u << 11,
    GB_PROV_STYLE_PIXEL_SNAP = 1u << 12,
    GB_PROV_STYLE_ALL = 0x1f00u
};
struct gb_provider_node {
    uint32_t parent; /* UINT32_MAX at root 0; strictly < i for i > 0. */
    uint32_t hit_id;
    float x, y, width, height;
    float radius;
    uint32_t clip;
    uint64_t reserved;
};
static_assert(sizeof(struct gb_provider_node) == 40);

struct gb_provider_cmd {
    uint32_t node;
    uint32_t kind;
    float x, y, w, h;
    float radius, stroke_width;
    struct gb_linear_color color;
    uint32_t text_offset, text_len;
};
static_assert(sizeof(struct gb_provider_cmd) == 56);

/* A view borrows an immutable GWP1 blob admitted by the image reader or
 * paint producer. Its header, indices, strings and optional trailer are total. */
struct gb_provider_view {
    struct gb_bytes bytes;
};
void gb_provider_view_measure(struct gb_provider_view view, struct gb_geometry_measurement *out);
bool gb_provider_view_caret(struct gb_provider_view view, float rect[4]);
int gb_provider_subtree_validate(struct gb_bytes blob);
int gb_provider_subtree_measure(struct gb_bytes blob, struct gb_geometry_measurement *out);
/* 1 = caret present (writes x,y,w,h), 0 = absent, <0 = invalid. */
int gb_provider_subtree_caret(struct gb_bytes blob, float rect[4]);

/* Native immutable draw stream, never a wire format. Payloads have eight-byte
 * alignment. Rectangle commands contain x/y/width/height in logical units;
 * text contains its content origin and width plus a leased prepared text run.
 * CLIP/RCLIP replace the effective clip; RESET restores the target viewport.
 * Intersections are resolved by the producer. State records appear only before
 * a draw that needs a different clip, with no renderer traversal/clip stack. */
enum gb_paint_kind : uint32_t {
    GB_PAINT_FILL,
    GB_PAINT_CLIP,
    GB_PAINT_TEXT,
    GB_PAINT_RESET,
    GB_PAINT_IMAGE,
    GB_PAINT_SHADOW,
    GB_PAINT_BOX,
    GB_PAINT_RCLIP,
    GB_PAINT_LAYER_PUSH,
    GB_PAINT_LAYER_POP,
    GB_PAINT_TEXT_EXT,
    GB_PAINT_PROVIDER
};
struct gb_paint_header {
    uint64_t node;
    enum gb_paint_kind kind;
    uint32_t value; /* Fill color, shadow ordinal, or selected image index. */
};
struct gb_paint_rect {
    struct gb_paint_header header;
    double x, y, width, height;
};
struct gb_paint_rclip {
    struct gb_paint_header header;
    double x, y, width, height;
    double rx, ry, rwidth, rheight;
    float radii[4];
    uint32_t parent_rclip, pad;
};
static_assert(sizeof(struct gb_paint_rclip) % 8 == 0);
struct gb_paint_box {
    struct gb_paint_header header;
    double x, y, width, height;
    uint32_t background;
    uint32_t pad;
    struct gb_visual_style visual;
};
static_assert(sizeof(struct gb_paint_box) % 8 == 0);
struct gb_paint_layer {
    struct gb_paint_header header;
    double x, y, width, height;
    float opacity, pad;
};
static_assert(sizeof(struct gb_paint_layer) % 8 == 0);
enum {
    GB_PAINT_TEXT_ELLIPSIS = 1u << 0,
    GB_PAINT_TEXT_LINEAR_FG = 1u << 1,
    GB_PAINT_TEXT_LINEAR_DEC = 1u << 2,
    GB_PAINT_TEXT_MARQUEE = 1u << 3
};
struct gb_paint_text_ext {
    struct gb_paint_header header;
    double x, y, width, height;
    const struct gb_text_run *run;
    struct gb_linear_color fg_linear;
    struct gb_linear_color dec_linear;
    double marquee_offset, marquee_cycle;
};
static_assert(sizeof(struct gb_paint_text_ext) % 8 == 0);
struct gb_paint_provider {
    struct gb_paint_header header;
    double x, y, width, height;
    const uint8_t *data;
    uint32_t length, pad;
    uint64_t identity;
};
static_assert(sizeof(struct gb_paint_provider) % 8 == 0);
struct gb_hit_bounds {
    double left, top, right, bottom;
};
struct gb_paint_hit {
    uint64_t frame; /* Physical box index in the retained geometry frame. */
    struct gb_hit_bounds box;
};
static_assert(sizeof(struct gb_paint_hit) == 40);
struct gb_paint_text {
    struct gb_paint_header header;
    double x, y, width;
    const struct gb_text_run *run;
};
struct gb_image_run {
    struct gb_pixel_asset *asset;
    uint32_t representation;
};
struct gb_paint_image {
    struct gb_paint_header header;
    double x, y, width, height;
    struct gb_pixel_asset *asset;
};
enum gb_paint_interactive : uint8_t {
    GB_PAINT_INTERACTIVE_AUTO = 0,
    GB_PAINT_INTERACTIVE_YES = 1,
    GB_PAINT_INTERACTIVE_NO = 2
};
struct gb_paint_item {
    uint32_t background;
    const struct gb_text_run *text;
    const struct gb_image_run *image;
    const struct gb_visual_style *visual;
    struct gb_bytes provider_subtree;
    uint64_t provider_identity;
    double marquee_offset;
    double marquee_cycle;
    enum gb_paint_interactive interactive;
    /* Only the immutable scene image reader can vouch for the returned GWP1 bytes. */
    bool provider_admitted;
    bool has_box_override;
    bool has_box_override_phys;
    struct gb_layout_log_box box_override_sp120;
    struct gb_layout_phys_box box_override_phys;
};
struct gb_paint_source {
    void *owner;
    void (*acquire)(void *owner);
    void (*release)(void *owner);
    int (*item)(const void *owner, uint64_t node, uint64_t source, struct gb_paint_item *item);
    bool hit_test;
    void (*follower)(void *owner, uint64_t node, struct gb_paint_item *item);
};
struct gb_paint_counts {
    size_t draws, texts, clips;
};
struct gb_material_box {
    uint64_t source;
    double radius; /* Negative selects the output corner policy, automatic by default. */
    struct gb_layout_log_box rect; /* Surface-local logical subpixels, 120 per pixel. */
};
static inline struct gb_material_rect gb_material_layout_rect(const struct gb_material_box *box,
                                                              double scale)
{
    double k = scale / 120.;
    struct gb_material_rect rect = {
        box->rect.u0 * k, box->rect.v0 * k, ((double)box->rect.u1 - box->rect.u0) * k,
        ((double)box->rect.v1 - box->rect.v0) * k, box->radius < 0 ? -1 : box->radius * scale};
    return rect;
}
/* Resolve by source order, before device rounding, cropping or grouping.
 * Only view-relative elements participate in the UI scale. */
static inline struct gb_material_rect gb_material_source_rect(const struct gb_surface_face *face,
                                                              const struct gb_material_box *boxes,
                                                              uint32_t index, double ui)
{
    struct gb_material_rect b = {0, 0, (double)face->width, (double)face->height, -1};
    if (face->layout)
        b = gb_material_layout_rect(&boxes[index], ui);
    else if (face->elements.length && !gb_material_uses_view(face->elements))
        b = gb_material_rect_at(face->elements, index);
    return face->interactive ? gb_glass_control_rect(b, 1. / gb_scale_factor(face->backing)) : b;
}
struct gb_paint_frame;
uint32_t gb_paint_material_count(const struct gb_paint_frame *frame);
const struct gb_material_box *gb_paint_material_boxes(const struct gb_paint_frame *frame);
/* Half-open byte range of the element's own commands and descendants.
 * Local to this paint stream, independent of the exported hit geometry. */
struct gb_material_content {
    size_t begin, end;
};
struct gb_material_content gb_paint_material_content(const struct gb_paint_frame *frame,
                                                     uint32_t ordinal);
bool gb_paint_material_only(const struct gb_paint_frame *frame);
struct gb_paint_counts gb_paint_frame_counts(const struct gb_paint_frame *frame);
int gb_paint_prepare(struct gb_geometry_frame *geometry, const struct gb_paint_source *source,
                     uint64_t scene, uint64_t generation, size_t budget,
                     struct gb_paint_frame **out, struct gb_geometry_error *error);
int gb_paint_prepare_reclaim(struct gb_geometry_frame *geometry,
                             const struct gb_paint_source *source, uint64_t scene,
                             uint64_t generation, gb_raster_scale scale, size_t budget,
                             const struct gb_workspace_reclaimer *reclaimer,
                             struct gb_paint_frame **out, struct gb_geometry_error *error);
void gb_paint_frame_acquire(struct gb_paint_frame *frame);
void gb_paint_frame_release(struct gb_paint_frame *frame);
void gb_paint_frame_rebind_owner(struct gb_paint_frame *frame, void *owner,
                                 void (*acquire)(void *owner), void (*release)(void *owner));
const void *gb_paint_frame_commands(const struct gb_paint_frame *frame, size_t *bytes);
uint64_t gb_paint_frame_scene(const struct gb_paint_frame *frame);
uint64_t gb_paint_frame_generation(const struct gb_paint_frame *frame);
gb_raster_scale gb_paint_frame_scale(const struct gb_paint_frame *frame);
const struct gb_geometry_frame *gb_paint_frame_geometry(const struct gb_paint_frame *frame);
size_t gb_paint_frame_allocation(const struct gb_paint_frame *frame);
uint64_t gb_paint_frame_hit_count(const struct gb_paint_frame *frame);
const struct gb_paint_hit *gb_paint_frame_hits(const struct gb_paint_frame *frame);
bool gb_paint_frame_same_hits(const struct gb_paint_frame *a, const struct gb_paint_frame *b);
/* Pre-snapped physical coordinate & single-pass sp120 Wayland region accessors. */
bool gb_paint_frame_has_phys(const struct gb_paint_frame *frame);
gb_raster_scale gb_paint_frame_phys_scale(const struct gb_paint_frame *frame);
bool gb_paint_frame_op_phys(const struct gb_paint_frame *frame, size_t cmd_offset,
                            struct gb_layout_phys_box *out_phys, int32_t *out_baseline_py);
const struct gb_layout_log_box *gb_paint_frame_input_rects_sp120(const struct gb_paint_frame *frame,
                                                                 size_t *count);
const struct gb_layout_log_box *
gb_paint_frame_opaque_rects_sp120(const struct gb_paint_frame *frame, size_t *count);
size_t gb_paint_frame_box_override_count(const struct gb_paint_frame *frame);
bool gb_paint_frame_box_override_at(const struct gb_paint_frame *frame, size_t index,
                                    uint64_t *out_node, struct gb_layout_log_box *out_sp120);
#ifdef __cplusplus
}
#endif
#endif
