#ifndef GAYBAR_SCENE_BOX_STYLE_H
#define GAYBAR_SCENE_BOX_STYLE_H
#include "box.h"
#include "style_reader.h"
enum gb_box_field : uint8_t {
    GB_BOX_GROW = GB_BOX_LENGTH_COUNT,
    GB_BOX_SHRINK,
    GB_BOX_PRIORITY,
    GB_BOX_ALIGN,
    GB_BOX_ALIGN_SELF,
    GB_BOX_JUSTIFY,
    GB_BOX_ALIGN_CONTENT,
    GB_BOX_WRAP_FIELD,
    GB_BOX_OVERFLOW,
    GB_BOX_ELIDABLE_FIELD,
    GB_BOX_BORDER_TOP_WIDTH,
    GB_BOX_BORDER_RIGHT_WIDTH,
    GB_BOX_BORDER_BOTTOM_WIDTH,
    GB_BOX_BORDER_LEFT_WIDTH,
    GB_BOX_COLUMNS_FIELD,
    GB_BOX_ROWS_FIELD,
    GB_BOX_SCROLL_X_FIELD,
    GB_BOX_SCROLL_Y_FIELD,
    GB_BOX_FIREWALL_FIELD,
    GB_BOX_HYSTERESIS_FIELD,
    GB_BOX_FOLLOWER_FIELD,
    GB_BOX_FOLLOWER_TAU_FIELD,
    GB_BOX_GLASS_FIELD,
    GB_BOX_FIELD_COUNT
};
struct gb_box_origin {
    uint32_t usage, value;
};
struct gb_box_profile {
    struct gb_box_style style;
    struct gb_box_ext ext;
    struct gb_box_origin origins[GB_BOX_FIELD_COUNT];
};
struct gb_box_profile gb_box_profile_default(void);
/* All box properties reset on a child unless explicitly inherited. Percent and
 * intrinsic lengths are computed symbolic values, not yet used coordinates.
 * Shorthand expansion compares (layer rank, longhand specificity); KDL member
 * order is irrelevant. Each winning named declaration is type-checked even if
 * some components are superseded. Unknown domain properties remain unclaimed.
 * No reader/parent borrow survives. Output is unchanged on failure. budget
 * covers temporary percentage-string storage; the caller owns the fixed result.
 * C-locale library bookkeeping is outside that tracked allocation quota. */
int gb_box_prepare(struct gb_box_profile *out, const struct gb_style_reader *reader,
                   const struct gb_box_profile *parent, size_t budget,
                   struct gb_style_error *error);
bool gb_box_property(struct gb_bytes name);
#endif
