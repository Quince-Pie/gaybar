#include "box.h"
#include <errno.h>
#include <float.h>
#include <math.h>

static_assert(GB_BOX_LENGTH_COUNT * 3 <= 64 && GB_BOX_NONE < 8);
static_assert(sizeof(struct gb_box_style) == 192);
static_assert(sizeof(struct gb_grid_track) == 16);
static_assert(sizeof(struct gb_box_ext) == 1088 && sizeof(struct gb_box_ext) % 8 == 0);
static const struct gb_box_ext default_box_ext = {0};
const struct gb_box_ext *gb_box_style_ext(const struct gb_box_style *s)
{
    if (!s || s->ext_tag != GB_BOX_EXT_MAGIC)
        return &default_box_ext;
    return (const struct gb_box_ext *)(const void *)(s + 1);
}
bool gb_box_ext_is_default(const struct gb_box_ext *ext)
{
    if (!ext)
        return true;
    for (unsigned i = 0; i < 4; ++i)
        if (ext->border[i] != 0)
            return false;
    return ext->scroll[0] == 0 && ext->scroll[1] == 0 && !ext->grid_cols && !ext->grid_rows &&
           !ext->col_count && !ext->row_count;
}
int gb_box_ext_validate(const struct gb_box_ext *ext)
{
    if (!ext)
        return -EINVAL;
    if (ext->col_count > GB_GRID_MAX_TRACKS || ext->row_count > GB_GRID_MAX_TRACKS)
        return -EINVAL;
    for (unsigned i = 0; i < 4; ++i)
        if (!isfinite(ext->border[i]) || ext->border[i] < 0)
            return -EINVAL;
    for (unsigned i = 0; i < 2; ++i)
        if (!isfinite(ext->scroll[i]) || ext->scroll[i] < 0)
            return -EINVAL;
    for (uint32_t i = 0; i < ext->col_count; ++i) {
        if (ext->cols[i].unit > GB_GRID_MAX_CONTENT || ext->cols[i].pad ||
            !isfinite(ext->cols[i].value) || ext->cols[i].value < 0 ||
            (ext->cols[i].unit == GB_GRID_FR && ext->cols[i].value <= 0))
            return -EINVAL;
    }
    for (uint32_t i = 0; i < ext->row_count; ++i) {
        if (ext->rows[i].unit > GB_GRID_MAX_CONTENT || ext->rows[i].pad ||
            !isfinite(ext->rows[i].value) || ext->rows[i].value < 0 ||
            (ext->rows[i].unit == GB_GRID_FR && ext->rows[i].value <= 0))
            return -EINVAL;
    }
    return 0;
}
struct gb_box_style gb_box_style_default(void)
{
    struct gb_box_style s = {.shrink = 1,
                             .align = GB_FLOW_STRETCH,
                             .align_self = GB_BOX_ALIGN_AUTO,
                             .align_content = GB_FLOW_PACK_STRETCH,
                             .flags = GB_BOX_ELIDABLE};
    for (unsigned i = 0; i <= GB_BOX_BASIS; ++i) {
        unsigned unit = i == GB_BOX_MAX_WIDTH || i == GB_BOX_MAX_HEIGHT ? GB_BOX_NONE : GB_BOX_AUTO;
        s.units |= (uint64_t)unit << (i * 3);
    }
    return s;
}
struct gb_box_length gb_box_length_get(const struct gb_box_style *s, enum gb_box_length_slot slot)
{
    if (!s || slot >= GB_BOX_LENGTH_COUNT)
        return (struct gb_box_length){(double)NAN, GB_BOX_AUTO};
    return (struct gb_box_length){s->lengths[slot],
                                  (enum gb_box_unit)((s->units >> (slot * 3)) & 7)};
}
int gb_box_length_resolve(const struct gb_box_style *s, enum gb_box_length_slot slot, double basis,
                          double automatic, double min_content, double max_content, double *out)
{
    if (!s || !out || slot >= GB_BOX_LENGTH_COUNT)
        return -EINVAL;
    struct gb_box_length l = gb_box_length_get(s, slot);
    if ((slot > GB_BOX_BASIS && l.unit != GB_BOX_PX && l.unit != GB_BOX_PERCENT) ||
        (l.unit == GB_BOX_NONE && slot != GB_BOX_MAX_WIDTH && slot != GB_BOX_MAX_HEIGHT))
        return -EINVAL;
    double value;
    switch (l.unit) {
    case GB_BOX_PX:
        if (!isfinite(l.value))
            return -EINVAL;
        value = l.value;
        break;
    case GB_BOX_PERCENT: {
        if (!isfinite(l.value) || (!isnan(basis) && basis < 0))
            return -EINVAL;
        if (l.value == 0) {
            value = 0;
            break;
        }
        if (!isfinite(basis))
            return -EAGAIN;
        long double precise = (long double)l.value * (long double)basis / 100;
        if (!isfinite(precise) || fabsl(precise) > (long double)DBL_MAX)
            return -ERANGE;
        value = (double)precise;
        if (precise != 0 && value == 0)
            return -ERANGE;
        break;
    }
    case GB_BOX_AUTO:
        value = automatic;
        break;
    case GB_BOX_MIN_CONTENT:
        value = min_content;
        break;
    case GB_BOX_MAX_CONTENT:
        value = max_content;
        break;
    case GB_BOX_NONE:
        value = HUGE_VAL;
        break;
    default:
        return -EINVAL;
    }
    if (isnan(value))
        return -EAGAIN;
    bool margin = slot >= GB_BOX_MARGIN_TOP && slot <= GB_BOX_MARGIN_LEFT;
    if ((!margin && value < 0) || value == -HUGE_VAL)
        return -EINVAL;
    *out = value;
    return 0;
}
static int box_sum(double a, double b, double *out)
{
    long double value = (long double)a + (long double)b;
    if (!isfinite(value) || fabsl(value) > (long double)DBL_MAX)
        return -ERANGE;
    *out = (double)value;
    return 0;
}
int gb_box_spacing_resolve(const struct gb_box_style *s, const double basis[2],
                           struct gb_box_spacing *out)
{
    if (!s || !basis || !out)
        return -EINVAL;
    struct gb_box_spacing result;
    const struct gb_box_ext *ext = gb_box_style_ext(s);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned axis = i % 2 ? 0 : 1;
        int r =
            gb_box_length_resolve(s, (enum gb_box_length_slot)(GB_BOX_PADDING_TOP + i), basis[axis],
                                  (double)NAN, (double)NAN, (double)NAN, &result.padding[i]);
        if (!r && ext->border[i] != 0) {
            if (!isfinite(ext->border[i]) || ext->border[i] < 0)
                r = -EINVAL;
            else
                r = box_sum(result.padding[i], ext->border[i], &result.padding[i]);
        }
        if (!r)
            r = gb_box_length_resolve(s, (enum gb_box_length_slot)(GB_BOX_MARGIN_TOP + i),
                                      basis[axis], (double)NAN, (double)NAN, (double)NAN,
                                      &result.margin[i]);
        if (r)
            return r;
    }
    for (unsigned axis = 0; axis < 2; ++axis) {
        int r = gb_box_length_resolve(s, (enum gb_box_length_slot)(GB_BOX_COLUMN_GAP + axis),
                                      basis[axis], (double)NAN, (double)NAN, (double)NAN,
                                      &result.gap[axis]);
        if (r)
            return r;
    }
    *out = result;
    return 0;
}
static int box_axis(const struct gb_box_style *s, unsigned axis, double basis, double padding,
                    struct gb_box_content content, bool main, struct gb_flex_item *out)
{
    if (!isfinite(padding) || padding < 0 || !isfinite(content.minimum) || content.minimum < 0 ||
        !isfinite(content.preferred) || content.preferred < 0 || !isfinite(content.maximum) ||
        content.maximum < content.minimum)
        return -EINVAL;
    double minimum_content, preferred_content, maximum_content;
    int r = box_sum(content.minimum, padding, &minimum_content);
    if (!r)
        r = box_sum(content.preferred, padding, &preferred_content);
    if (!r)
        r = box_sum(content.maximum, padding, &maximum_content);
    if (r)
        return r;
    enum gb_box_length_slot size_slot = (enum gb_box_length_slot)(GB_BOX_WIDTH + axis);
    struct gb_flex_item item = {.grow = s->grow, .shrink = s->shrink};
    r = gb_box_length_resolve(s, size_slot, basis, preferred_content, minimum_content,
                              maximum_content, &item.preferred);
    if (!r)
        r = gb_box_length_resolve(s, (enum gb_box_length_slot)(GB_BOX_MAX_WIDTH + axis), basis,
                                  HUGE_VAL, minimum_content, maximum_content, &item.maximum);
    if (r)
        return r;
    double automatic = padding;
    if (main && s->overflow == GB_BOX_VISIBLE) {
        automatic = fmin(minimum_content, item.maximum);
        if (gb_box_length_get(s, size_slot).unit != GB_BOX_AUTO)
            automatic = fmin(automatic, item.preferred);
    }
    r = gb_box_length_resolve(s, (enum gb_box_length_slot)(GB_BOX_MIN_WIDTH + axis), basis,
                              automatic, minimum_content, maximum_content, &item.minimum);
    if (r)
        return r;
    item.minimum = fmax(item.minimum, padding);
    if (!isfinite(item.minimum) || !isfinite(item.preferred) || item.minimum > item.maximum)
        return -EINVAL;
    if (main && gb_box_length_get(s, GB_BOX_BASIS).unit != GB_BOX_AUTO) {
        r = gb_box_length_resolve(s, GB_BOX_BASIS, basis, item.preferred, minimum_content,
                                  maximum_content, &item.preferred);
        if (r)
            return r;
        if (!isfinite(item.preferred))
            return -EINVAL;
    }
    *out = item;
    return 0;
}
int gb_box_axis_prepare(const struct gb_box_style *s, unsigned axis, double basis,
                        const struct gb_box_spacing *space, struct gb_box_content content,
                        bool main, struct gb_flex_item *out)
{
    if (!s || !space || !out || axis > 1)
        return -EINVAL;
    unsigned before = axis ? 0 : 3, after = axis ? 2 : 1;
    double padding;
    int r = box_sum(space->padding[before], space->padding[after], &padding);
    return r ? r : box_axis(s, axis, basis, padding, content, main, out);
}
int gb_box_flow_item_prepare(const struct gb_box_style *s, const struct gb_box_style *parent,
                             bool column, const double basis[2], const struct gb_box_spacing *space,
                             struct gb_box_content content, struct gb_flow_item *out)
{
    if (!s || !parent || !basis || !space || !out)
        return -EINVAL;
    unsigned axis = column ? 1 : 0, before = column ? 0 : 3, after = column ? 2 : 1;
    unsigned cross_before = column ? 3 : 0, cross_after = column ? 1 : 2;
    double padding;
    int r = box_sum(space->padding[before], space->padding[after], &padding);
    struct gb_flow_item item = {.main_before = space->margin[before],
                                .main_after = space->margin[after],
                                .cross_before = space->margin[cross_before],
                                .cross_after = space->margin[cross_after],
                                .priority = s->priority,
                                .align = s->align_self == GB_BOX_ALIGN_AUTO
                                             ? parent->align
                                             : (enum gb_flow_align)s->align_self,
                                .elidable = (s->flags & GB_BOX_ELIDABLE) != 0};
    if (!r)
        r = box_axis(s, axis, basis[axis], padding, content, true, &item.main);
    if (r)
        return r;
    *out = item;
    return 0;
}
int gb_box_flow_measure_prepare(const struct gb_box_style *s, bool column, const double basis[2],
                                const struct gb_box_spacing *space, struct gb_box_content content,
                                double baseline, struct gb_flow_measurement *out)
{
    if (!s || !basis || !space || !out || !isfinite(baseline))
        return -EINVAL;
    unsigned axis = column ? 0 : 1, before = column ? 3 : 0, after = column ? 1 : 2;
    double padding;
    int r = box_sum(space->padding[before], space->padding[after], &padding);
    struct gb_flex_item axis_item;
    if (!r)
        r = box_axis(s, axis, basis[axis], padding, content, false, &axis_item);
    if (r)
        return r;
    if (gb_box_length_get(s, (enum gb_box_length_slot)(GB_BOX_WIDTH + axis)).unit != GB_BOX_AUTO) {
        double fixed = fmax(axis_item.minimum, fmin(axis_item.maximum, axis_item.preferred));
        axis_item.minimum = axis_item.maximum = fixed;
    }
    struct gb_flow_measurement result = {axis_item.preferred, 0, axis_item.minimum,
                                         axis_item.maximum};
    r = box_sum(space->padding[before], baseline, &result.baseline);
    if (r)
        return r;
    *out = result;
    return 0;
}
int gb_box_flow_options_prepare(const struct gb_box_style *s, bool column, const double border[2],
                                const struct gb_box_spacing *space, struct gb_flow_options *out)
{
    if (!s || !border || !space || !out)
        return -EINVAL;
    double content[2];
    for (unsigned axis = 0; axis < 2; ++axis) {
        if (isnan(border[axis]) || border[axis] < 0)
            return -EINVAL;
        unsigned before = axis ? 0 : 3, after = axis ? 2 : 1;
        double padding;
        int r = box_sum(space->padding[before], space->padding[after], &padding);
        if (r)
            return r;
        if (border[axis] < padding)
            return -EINVAL;
        content[axis] = border[axis] - padding;
    }
    *out = (struct gb_flow_options){.main = content[column ? 1 : 0],
                                    .cross = content[column ? 0 : 1],
                                    .gap = space->gap[column ? 1 : 0],
                                    .line_gap = space->gap[column ? 0 : 1],
                                    .justify = s->justify,
                                    .align_content = s->align_content,
                                    .wrap = (s->flags & GB_BOX_WRAP) != 0,
                                    .elide = s->overflow == GB_BOX_ELIDE};
    return 0;
}
