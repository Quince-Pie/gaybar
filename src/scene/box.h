#ifndef GAYBAR_SCENE_BOX_H
#define GAYBAR_SCENE_BOX_H
#include "flow.h"
#ifdef __cplusplus
extern "C" {
#endif
enum gb_box_length_slot : uint8_t {
    GB_BOX_WIDTH,
    GB_BOX_HEIGHT,
    GB_BOX_MIN_WIDTH,
    GB_BOX_MIN_HEIGHT,
    GB_BOX_MAX_WIDTH,
    GB_BOX_MAX_HEIGHT,
    GB_BOX_BASIS,
    GB_BOX_PADDING_TOP,
    GB_BOX_PADDING_RIGHT,
    GB_BOX_PADDING_BOTTOM,
    GB_BOX_PADDING_LEFT,
    GB_BOX_MARGIN_TOP,
    GB_BOX_MARGIN_RIGHT,
    GB_BOX_MARGIN_BOTTOM,
    GB_BOX_MARGIN_LEFT,
    GB_BOX_COLUMN_GAP,
    GB_BOX_ROW_GAP,
    GB_BOX_LENGTH_COUNT
};
enum gb_box_unit : uint8_t {
    GB_BOX_PX,
    GB_BOX_PERCENT,
    GB_BOX_AUTO,
    GB_BOX_MIN_CONTENT,
    GB_BOX_MAX_CONTENT,
    GB_BOX_NONE
};
enum gb_box_overflow : uint8_t {
    GB_BOX_VISIBLE,
    GB_BOX_CLIP,
    GB_BOX_ELLIPSIS,
    GB_BOX_ELIDE,
    GB_BOX_SCROLL
};
enum {
    GB_BOX_WRAP = 1,
    GB_BOX_ELIDABLE = 2,
    GB_BOX_FOLLOWER = 4,
    GB_BOX_GLASS = 8,
    GB_BOX_GLASS_ROUNDED = 16,
    GB_BOX_ALIGN_AUTO = 255,
    GB_BOX_EXT_MAGIC = 0x47,
    GB_GRID_MAX_TRACKS = 32
};
enum gb_grid_unit : uint8_t {
    GB_GRID_AUTO = 0,
    GB_GRID_PX = 1,
    GB_GRID_PERCENT = 2,
    GB_GRID_FR = 3,
    GB_GRID_MIN_CONTENT = 4,
    GB_GRID_MAX_CONTENT = 5
};
enum gb_box_firewall : uint8_t {
    GB_BOX_FIREWALL_NONE = 0,
    GB_BOX_FIREWALL_FIXED = 1,
    GB_BOX_FIREWALL_TABULAR = 2,
    GB_BOX_FIREWALL_HYSTERESIS = 3
};
struct gb_grid_track {
    double value;
    uint32_t unit, pad;
};
struct gb_box_ext {
    double border[4];   /* top, right, bottom, left in logical px >= 0 */
    double scroll[2];   /* scroll_x, scroll_y in logical px >= 0 */
    uint32_t grid_cols; /* >0 when columns = N integer shorthand (repeat(N, 1fr)) */
    uint32_t grid_rows; /* >0 when rows = N integer shorthand (repeat(N, 1fr)) */
    uint32_t col_count; /* explicit track count in cols[] (0..GB_GRID_MAX_TRACKS) */
    uint32_t row_count; /* explicit track count in rows[] (0..GB_GRID_MAX_TRACKS) */
    struct gb_grid_track cols[GB_GRID_MAX_TRACKS];
    struct gb_grid_track rows[GB_GRID_MAX_TRACKS];
};
/* Native immutable profile. Three bits per length preserve units without
 * padding every common scalar to sixteen bytes. Percent values remain in
 * percent units (20 means 20%), not a prematurely rounded ratio. Exact
 * 192 bytes (3 cache lines) with zero implicit padding for memcmp determinism. */
struct gb_box_style {
    double lengths[GB_BOX_LENGTH_COUNT];
    uint64_t units;
    double grow, shrink;
    int64_t priority;
    double hysteresis;   /* Schmitt-trigger recovery threshold in logical px >= 0 */
    double follower_tau; /* Subpixel follower time constant in ms (> 0 when set, 0 = default) */
    enum gb_flow_align align;
    uint8_t align_self;
    enum gb_flow_pack justify, align_content;
    enum gb_box_overflow overflow;
    enum gb_box_firewall firewall;
    uint8_t flags;
    uint8_t ext_tag; /* 0 = standalone; GB_BOX_EXT_MAGIC = adjacent struct gb_box_ext follows */
};
struct gb_box_length {
    double value;
    enum gb_box_unit unit;
};
struct gb_box_spacing {
    double padding[4], margin[4]; /* top, right, bottom, left */
    double gap[2];                /* horizontal, vertical */
};
struct gb_box_content {
    double minimum, preferred, maximum; /* Content intrinsic sizes, excluding padding. */
};
struct gb_box_style gb_box_style_default(void);
const struct gb_box_ext *gb_box_style_ext(const struct gb_box_style *style);
bool gb_box_ext_is_default(const struct gb_box_ext *ext);
int gb_box_ext_validate(const struct gb_box_ext *ext);
struct gb_box_length gb_box_length_get(const struct gb_box_style *style,
                                       enum gb_box_length_slot slot);
/* Resolve only the selected dependency. NaN means an unavailable contextual
 * value; a nonzero percent needs a finite nonnegative basis. EAGAIN identifies
 * a missing basis/intrinsic/automatic value, never an implicit zero fallback.
 * Zero percent is known even with an unavailable basis. Contextual infinity may
 * represent an unbounded constraint. The consumer defines the basis/automatic
 * policy for its query; this function does not invent a parent size. Overflow
 * and nonzero underflow fail. All failures preserve *value. */
int gb_box_length_resolve(const struct gb_box_style *style, enum gb_box_length_slot slot,
                          double basis, double automatic, double min_content, double max_content,
                          double *value);
/* Native flow policy. Widths/heights are border-box lengths. Spacing percentages
 * use the supplied containing-box basis in the corresponding physical axis.
 * Resolve spacing once and retain it across the element's measurement queries.
 * Main auto-min is content-based for visible overflow, capped by a specified
 * size and maximum; other overflow modes use padding as their auto-min. Cross
 * auto-min is padding. Explicit sizes respect all min/max bounds. */
int gb_box_spacing_resolve(const struct gb_box_style *style, const double basis[2],
                           struct gb_box_spacing *spacing);
int gb_box_flow_item_prepare(const struct gb_box_style *style, const struct gb_box_style *parent,
                             bool column, const double basis[2],
                             const struct gb_box_spacing *spacing,
                             struct gb_box_content main_content, struct gb_flow_item *item);
/* Cross content must come from measurement at the allocated main size. Baseline
 * is in content cross-axis coordinates; padding is added here. This exports
 * resolved cross bounds at the earliest point with the required measurements. */
int gb_box_flow_measure_prepare(const struct gb_box_style *style, bool column,
                                const double basis[2], const struct gb_box_spacing *spacing,
                                struct gb_box_content cross_content, double baseline,
                                struct gb_flow_measurement *measurement);
int gb_box_flow_options_prepare(const struct gb_box_style *style, bool column,
                                const double border[2], const struct gb_box_spacing *spacing,
                                struct gb_flow_options *options);
/* Prepared bounds/preferred border size for one axis. main applies the native
 * flow auto-min and flex-basis rules; false supplies ordinary box-size bounds
 * without turning a preferred dimension into an immutable size. */
int gb_box_axis_prepare(const struct gb_box_style *style, unsigned axis, double basis,
                        const struct gb_box_spacing *spacing, struct gb_box_content content,
                        bool main, struct gb_flex_item *item);
#ifdef __cplusplus
}
#endif
#endif
