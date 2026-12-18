#include "box_style.h"
#include <errno.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { BOX_PADDING = GB_BOX_FIELD_COUNT, BOX_MARGIN, BOX_GAP, BOX_BORDER_WIDTH };
struct box_spelling {
    const char *name;
    uint8_t field;
};
static const struct box_spelling box_names[] = {{"align", GB_BOX_ALIGN},
                                                {"align_content", GB_BOX_ALIGN_CONTENT},
                                                {"align_self", GB_BOX_ALIGN_SELF},
                                                {"border_bottom_width", GB_BOX_BORDER_BOTTOM_WIDTH},
                                                {"border_left_width", GB_BOX_BORDER_LEFT_WIDTH},
                                                {"border_right_width", GB_BOX_BORDER_RIGHT_WIDTH},
                                                {"border_top_width", GB_BOX_BORDER_TOP_WIDTH},
                                                {"border_width", BOX_BORDER_WIDTH},
                                                {"column_gap", GB_BOX_COLUMN_GAP},
                                                {"columns", GB_BOX_COLUMNS_FIELD},
                                                {"elidable", GB_BOX_ELIDABLE_FIELD},
                                                {"firewall", GB_BOX_FIREWALL_FIELD},
                                                {"flex", GB_BOX_GROW},
                                                {"flex_basis", GB_BOX_BASIS},
                                                {"flex_shrink", GB_BOX_SHRINK},
                                                {"follower", GB_BOX_FOLLOWER_FIELD},
                                                {"follower_tau", GB_BOX_FOLLOWER_TAU_FIELD},
                                                {"gap", BOX_GAP},
                                                {"glass", GB_BOX_GLASS_FIELD},
                                                {"height", GB_BOX_HEIGHT},
                                                {"hysteresis", GB_BOX_HYSTERESIS_FIELD},
                                                {"justify", GB_BOX_JUSTIFY},
                                                {"margin", BOX_MARGIN},
                                                {"margin_bottom", GB_BOX_MARGIN_BOTTOM},
                                                {"margin_left", GB_BOX_MARGIN_LEFT},
                                                {"margin_right", GB_BOX_MARGIN_RIGHT},
                                                {"margin_top", GB_BOX_MARGIN_TOP},
                                                {"max_height", GB_BOX_MAX_HEIGHT},
                                                {"max_width", GB_BOX_MAX_WIDTH},
                                                {"min_height", GB_BOX_MIN_HEIGHT},
                                                {"min_width", GB_BOX_MIN_WIDTH},
                                                {"overflow", GB_BOX_OVERFLOW},
                                                {"padding", BOX_PADDING},
                                                {"padding_bottom", GB_BOX_PADDING_BOTTOM},
                                                {"padding_left", GB_BOX_PADDING_LEFT},
                                                {"padding_right", GB_BOX_PADDING_RIGHT},
                                                {"padding_top", GB_BOX_PADDING_TOP},
                                                {"priority", GB_BOX_PRIORITY},
                                                {"row_gap", GB_BOX_ROW_GAP},
                                                {"rows", GB_BOX_ROWS_FIELD},
                                                {"scroll_x", GB_BOX_SCROLL_X_FIELD},
                                                {"scroll_y", GB_BOX_SCROLL_Y_FIELD},
                                                {"width", GB_BOX_WIDTH},
                                                {"wrap", GB_BOX_WRAP_FIELD}};
struct box_parser {
    locale_t locale;
    size_t budget;
};
static_assert(sizeof(struct gb_box_origin) == 8);
static_assert(offsetof(struct gb_box_profile, ext) == sizeof(struct gb_box_style));
static_assert(offsetof(struct gb_box_profile, origins) ==
              sizeof(struct gb_box_style) + sizeof(struct gb_box_ext));
static_assert(sizeof(struct gb_box_profile) ==
              sizeof(struct gb_box_style) + sizeof(struct gb_box_ext) +
                  GB_BOX_FIELD_COUNT * sizeof(struct gb_box_origin));
struct gb_box_profile gb_box_profile_default(void)
{
    struct gb_box_profile result = {.style = gb_box_style_default()};
    for (unsigned i = 0; i < GB_BOX_FIELD_COUNT; ++i)
        result.origins[i] = (struct gb_box_origin){GB_SCHEMA_NONE, GB_SCHEMA_NONE};
    return result;
}
static int box_fail(struct gb_style_error *e, int error, uint32_t usage, uint32_t value)
{
    if (e)
        *e = (struct gb_style_error){error, usage, value};
    return error;
}
static int box_name_compare(struct gb_bytes a, const char *b)
{
    size_t n = strlen(b), common = a.length < n ? a.length : n;
    int r = common ? memcmp(a.data, b, common) : 0;
    return r ? r : (a.length > n) - (a.length < n);
}
static bool box_equal(struct gb_bytes a, const char *b)
{
    return box_name_compare(a, b) == 0;
}
static int box_field(struct gb_bytes name)
{
    size_t low = 0, high = sizeof(box_names) / sizeof(*box_names);
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (box_name_compare(name, box_names[middle].name) > 0)
            low = middle + 1;
        else
            high = middle;
    }
    return low < sizeof(box_names) / sizeof(*box_names) && box_equal(name, box_names[low].name)
               ? box_names[low].field
               : -1;
}
bool gb_box_property(struct gb_bytes name)
{
    return box_field(name) >= 0;
}
static int box_number(struct gb_config_value v, double *out)
{
    double value;
    if (v.kind == GB_CONFIG_F64)
        memcpy(&value, &v.bits, sizeof(value));
    else if (v.kind == GB_CONFIG_I64) {
        int64_t integer;
        memcpy(&integer, &v.bits, sizeof(integer));
        value = (double)integer;
    } else if (v.kind == GB_CONFIG_U64)
        value = (double)v.bits;
    else
        return -EINVAL;
    if (!isfinite(value))
        return -ERANGE;
    *out = value;
    return 0;
}
static int box_suffixed(struct box_parser *p, struct gb_bytes text, const char *suffix, double *out)
{
    size_t slen = strlen(suffix);
    if (text.length <= slen || memcmp(text.data + text.length - slen, suffix, slen))
        return -EINVAL;
    size_t length = text.length - slen;
    for (size_t i = 0; i < length; ++i) {
        uint8_t c = text.data[i];
        if (!((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E'))
            return -EINVAL;
    }
    char local[96], *bytes = local;
    if (length + 1 > sizeof(local)) {
        if (length + 1 > p->budget)
            return -ENOSPC;
        bytes = malloc(length + 1);
        if (!bytes)
            return -ENOMEM;
    }
    memcpy(bytes, text.data, length);
    bytes[length] = 0;
    int r = 0;
    if (!p->locale) {
        p->locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
        if (!p->locale)
            r = errno ? -errno : -ENOMEM;
    }
    if (!r) {
        errno = 0;
        char *end;
        double value = strtod_l(bytes, &end, p->locale);
        if (end != bytes + length || end == bytes)
            r = -EINVAL;
        else if (!isfinite(value) || (errno == ERANGE && value == 0))
            r = -ERANGE;
        else
            *out = value;
    }
    if (bytes != local)
        free_sized(bytes, length + 1);
    return r;
}
static int box_percent(struct box_parser *p, struct gb_bytes text, double *out)
{
    return box_suffixed(p, text, "%", out);
}
static int box_control(const struct gb_style_reader *reader, struct gb_style_value v, int *control,
                       struct gb_style_error *error)
{
    *control = 0;
    if (v.value.kind != GB_CONFIG_TABLE || v.value.children.count != 1)
        return 0;
    struct gb_style_value child;
    int r = reader->get(reader->context, v.value.children.first, &child, error);
    if (r)
        return r;
    if (child.value.kind == GB_CONFIG_BOOL && child.value.bits)
        *control = box_equal(child.value.key, "inherit") ? 1
                   : box_equal(child.value.key, "initial") || box_equal(child.value.key, "unset")
                       ? 2
                       : 0;
    return 0;
}
static int box_length(struct box_parser *p, const struct gb_style_reader *reader,
                      struct gb_style_value v, unsigned slot, struct gb_box_length *out,
                      uint32_t *actual, struct gb_style_error *error)
{
    struct gb_box_length l = {.unit = GB_BOX_PX};
    *actual = v.resolved;
    int r;
    if (v.value.kind == GB_CONFIG_STRING) {
        if (box_equal(v.value.text, "auto"))
            l.unit = GB_BOX_AUTO;
        else if (box_equal(v.value.text, "min-content"))
            l.unit = GB_BOX_MIN_CONTENT;
        else if (box_equal(v.value.text, "max-content"))
            l.unit = GB_BOX_MAX_CONTENT;
        else if (box_equal(v.value.text, "none"))
            l.unit = GB_BOX_NONE;
        else {
            l.unit = GB_BOX_PERCENT;
            r = box_percent(p, v.value.text, &l.value);
            if (r)
                return r;
        }
    } else if (v.value.kind == GB_CONFIG_TABLE && v.value.children.count == 1) {
        struct gb_style_value child;
        r = reader->get(reader->context, v.value.children.first, &child, error);
        if (r)
            return r;
        *actual = child.resolved;
        if (box_equal(child.value.key, "percent"))
            l.unit = GB_BOX_PERCENT;
        else if (!box_equal(child.value.key, "px"))
            return -EINVAL;
        r = box_number(child.value, &l.value);
        if (r)
            return r;
    } else {
        r = box_number(v.value, &l.value);
        if (r)
            return r;
    }
    bool margin = slot >= GB_BOX_MARGIN_TOP && slot <= GB_BOX_MARGIN_LEFT;
    if ((!margin && l.value < 0) ||
        (slot > GB_BOX_BASIS && l.unit != GB_BOX_PX && l.unit != GB_BOX_PERCENT) ||
        (l.unit == GB_BOX_NONE && slot != GB_BOX_MAX_WIDTH && slot != GB_BOX_MAX_HEIGHT))
        return -EINVAL;
    *out = l;
    return 0;
}
static void box_set_length(struct gb_box_style *s, unsigned slot, struct gb_box_length value)
{
    unsigned shift = slot * 3;
    s->units = (s->units & ~(UINT64_C(7) << shift)) | ((uint64_t)value.unit << shift);
    s->lengths[slot] = value.value;
}
static int box_choice(struct gb_config_value v, const char *const *choices, unsigned count,
                      uint8_t *out)
{
    if (v.kind != GB_CONFIG_STRING)
        return -EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (box_equal(v.text, choices[i])) {
            *out = (uint8_t)i;
            return 0;
        }
    return -EINVAL;
}
static int box_scalar(struct gb_box_style *s, unsigned field, struct gb_config_value v)
{
    static const char *const align[] = {"start", "end", "center", "stretch", "baseline"};
    static const char *const pack[] = {"start",        "end",          "center", "space-between",
                                       "space-around", "space-evenly", "stretch"};
    static const char *const overflow[] = {"visible", "clip", "ellipsis", "elide", "scroll"};
    uint8_t choice;
    double number;
    int r;
    switch (field) {
    case GB_BOX_GROW:
    case GB_BOX_SHRINK:
        r = box_number(v, &number);
        if (r || number < 0)
            return r ? r : -EINVAL;
        if (field == GB_BOX_GROW)
            s->grow = number;
        else
            s->shrink = number;
        return 0;
    case GB_BOX_PRIORITY:
        if (v.kind == GB_CONFIG_I64)
            memcpy(&s->priority, &v.bits, sizeof(s->priority));
        else if (v.kind == GB_CONFIG_U64 && v.bits <= INT64_MAX)
            s->priority = (int64_t)v.bits;
        else
            return -EINVAL;
        return 0;
    case GB_BOX_ALIGN_SELF:
        if (v.kind == GB_CONFIG_STRING && box_equal(v.text, "auto")) {
            s->align_self = GB_BOX_ALIGN_AUTO;
            return 0;
        }
        [[fallthrough]];
    case GB_BOX_ALIGN:
        r = box_choice(v, align, 5, &choice);
        if (!r) {
            if (field == GB_BOX_ALIGN)
                s->align = (enum gb_flow_align)choice;
            else
                s->align_self = choice;
        }
        return r;
    case GB_BOX_JUSTIFY:
    case GB_BOX_ALIGN_CONTENT:
        r = box_choice(v, pack, field == GB_BOX_JUSTIFY ? 6 : 7, &choice);
        if (!r) {
            if (field == GB_BOX_JUSTIFY)
                s->justify = (enum gb_flow_pack)choice;
            else
                s->align_content = (enum gb_flow_pack)choice;
        }
        return r;
    case GB_BOX_OVERFLOW:
        r = box_choice(v, overflow, 5, &choice);
        if (!r)
            s->overflow = (enum gb_box_overflow)choice;
        return r;
    case GB_BOX_WRAP_FIELD:
    case GB_BOX_ELIDABLE_FIELD:
        if (v.kind != GB_CONFIG_BOOL)
            return -EINVAL;
        choice = field == GB_BOX_WRAP_FIELD ? GB_BOX_WRAP : GB_BOX_ELIDABLE;
        s->flags = (uint8_t)((s->flags & ~choice) | (v.bits ? choice : 0));
        return 0;
    default:
        return -EINVAL;
    }
}
static int box_px_value(struct box_parser *p, const struct gb_style_reader *reader,
                        struct gb_style_value v, double *out, uint32_t *actual,
                        struct gb_style_error *error)
{
    *actual = v.resolved;
    int r;
    if (v.value.kind == GB_CONFIG_STRING)
        r = box_suffixed(p, v.value.text, "px", out);
    else if (v.value.kind == GB_CONFIG_TABLE && v.value.children.count == 1) {
        struct gb_style_value child;
        r = reader->get(reader->context, v.value.children.first, &child, error);
        if (r)
            return r;
        *actual = child.resolved;
        if (!box_equal(child.value.key, "px"))
            return -EINVAL;
        r = box_number(child.value, out);
    } else
        r = box_number(v.value, out);
    if (!r && *out < 0)
        return -EINVAL;
    if (!r && *out == 0.0)
        *out = 0.0;
    return r;
}
static int box_ms_positive_value(struct box_parser *p, const struct gb_style_reader *reader,
                                 struct gb_style_value v, double *out, uint32_t *actual,
                                 struct gb_style_error *error)
{
    *actual = v.resolved;
    int r;
    if (v.value.kind == GB_CONFIG_STRING) {
        if (v.value.text.length >= 3 &&
            !memcmp(v.value.text.data + v.value.text.length - 2, "ms", 2)) {
            r = box_suffixed(p, v.value.text, "ms", out);
        } else if (v.value.text.length >= 2 && v.value.text.data[v.value.text.length - 1] == 's') {
            double sec = 0;
            r = box_suffixed(p, v.value.text, "s", &sec);
            if (!r) {
                long double ms = (long double)sec * 1000.0L;
                if (!isfinite(ms) || fabsl(ms) > (long double)DBL_MAX)
                    r = -ERANGE;
                else
                    *out = (double)ms;
            }
        } else {
            r = -EINVAL;
        }
    } else if (v.value.kind == GB_CONFIG_TABLE && v.value.children.count == 1) {
        struct gb_style_value child;
        r = reader->get(reader->context, v.value.children.first, &child, error);
        if (r)
            return r;
        *actual = child.resolved;
        if (box_equal(child.value.key, "ms")) {
            r = box_number(child.value, out);
        } else if (box_equal(child.value.key, "s")) {
            double sec = 0;
            r = box_number(child.value, &sec);
            if (!r) {
                long double ms = (long double)sec * 1000.0L;
                if (!isfinite(ms) || fabsl(ms) > (long double)DBL_MAX)
                    r = -ERANGE;
                else
                    *out = (double)ms;
            }
        } else {
            r = -EINVAL;
        }
    } else {
        r = box_number(v.value, out);
    }
    if (!r && (!isfinite(*out) || *out <= 0.0))
        return -EINVAL;
    return r;
}
static int box_grid_track(struct box_parser *p, const struct gb_style_reader *reader,
                          struct gb_style_value v, struct gb_grid_track *out, uint32_t *actual,
                          struct gb_style_error *error)
{
    *actual = v.resolved;
    *out = (struct gb_grid_track){0};
    int r;
    if (v.value.kind == GB_CONFIG_STRING) {
        if (box_equal(v.value.text, "auto")) {
            out->unit = GB_GRID_AUTO;
            return 0;
        }
        if (box_equal(v.value.text, "min-content")) {
            out->unit = GB_GRID_MIN_CONTENT;
            return 0;
        }
        if (box_equal(v.value.text, "max-content")) {
            out->unit = GB_GRID_MAX_CONTENT;
            return 0;
        }
        if (v.value.text.length >= 2 && v.value.text.data[v.value.text.length - 1] == '%') {
            r = box_suffixed(p, v.value.text, "%", &out->value);
            if (r || out->value < 0)
                return r ? r : -EINVAL;
            out->unit = GB_GRID_PERCENT;
            return 0;
        }
        if (v.value.text.length >= 3 &&
            !memcmp(v.value.text.data + v.value.text.length - 2, "fr", 2)) {
            r = box_suffixed(p, v.value.text, "fr", &out->value);
            if (r || out->value <= 0)
                return r ? r : -EINVAL;
            out->unit = GB_GRID_FR;
            return 0;
        }
        r = box_suffixed(p, v.value.text, "px", &out->value);
        if (r || out->value < 0)
            return r ? r : -EINVAL;
        out->unit = GB_GRID_PX;
        return 0;
    }
    if (v.value.kind == GB_CONFIG_TABLE && v.value.children.count == 1) {
        struct gb_style_value child;
        r = reader->get(reader->context, v.value.children.first, &child, error);
        if (r)
            return r;
        *actual = child.resolved;
        r = box_number(child.value, &out->value);
        if (r)
            return r;
        if (box_equal(child.value.key, "px") && out->value >= 0) {
            out->unit = GB_GRID_PX;
            return 0;
        }
        if (box_equal(child.value.key, "percent") && out->value >= 0) {
            out->unit = GB_GRID_PERCENT;
            return 0;
        }
        if (box_equal(child.value.key, "fr") && out->value > 0) {
            out->unit = GB_GRID_FR;
            return 0;
        }
        return -EINVAL;
    }
    r = box_number(v.value, &out->value);
    if (r || out->value < 0)
        return r ? r : -EINVAL;
    out->unit = GB_GRID_PX;
    return 0;
}
static int box_grid_template(struct box_parser *p, const struct gb_style_reader *reader,
                             struct gb_style_value v, uint32_t *repeat_count, uint32_t *track_count,
                             struct gb_grid_track tracks[GB_GRID_MAX_TRACKS],
                             uint32_t *failed_value, struct gb_style_error *error)
{
    *failed_value = v.resolved;
    if (v.value.kind == GB_CONFIG_U64 || v.value.kind == GB_CONFIG_I64 ||
        v.value.kind == GB_CONFIG_F64) {
        double count;
        int r = box_number(v.value, &count);
        if (r)
            return r;
        if (count < 1 || count > UINT32_MAX || floor(count) != count)
            return -EINVAL;
        *repeat_count = (uint32_t)count;
        *track_count = 0;
        memset(tracks, 0, sizeof(struct gb_grid_track) * GB_GRID_MAX_TRACKS);
        return 0;
    }
    if (v.value.kind != GB_CONFIG_ARRAY || !v.value.children.count ||
        v.value.children.count > GB_GRID_MAX_TRACKS)
        return v.value.kind == GB_CONFIG_ARRAY && v.value.children.count > GB_GRID_MAX_TRACKS
                   ? -ENOSPC
                   : -EINVAL;
    *repeat_count = 0;
    *track_count = v.value.children.count;
    memset(tracks, 0, sizeof(struct gb_grid_track) * GB_GRID_MAX_TRACKS);
    for (uint32_t i = 0; i < v.value.children.count; ++i) {
        struct gb_style_value item;
        int r = reader->get(reader->context, v.value.children.first + i, &item, error);
        if (r)
            return r;
        uint32_t actual = item.resolved;
        r = box_grid_track(p, reader, item, &tracks[i], &actual, error);
        if (r) {
            *failed_value = actual;
            return r;
        }
    }
    return 0;
}
static void box_copy_field(struct gb_box_profile *to, const struct gb_box_profile *from,
                           unsigned field)
{
    if (field < GB_BOX_LENGTH_COUNT) {
        box_set_length(&to->style, field,
                       gb_box_length_get(&from->style, (enum gb_box_length_slot)field));
        return;
    }
    switch (field) {
    case GB_BOX_GROW:
        to->style.grow = from->style.grow;
        break;
    case GB_BOX_SHRINK:
        to->style.shrink = from->style.shrink;
        break;
    case GB_BOX_PRIORITY:
        to->style.priority = from->style.priority;
        break;
    case GB_BOX_ALIGN:
        to->style.align = from->style.align;
        break;
    case GB_BOX_ALIGN_SELF:
        to->style.align_self = from->style.align_self;
        break;
    case GB_BOX_JUSTIFY:
        to->style.justify = from->style.justify;
        break;
    case GB_BOX_ALIGN_CONTENT:
        to->style.align_content = from->style.align_content;
        break;
    case GB_BOX_OVERFLOW:
        to->style.overflow = from->style.overflow;
        break;
    case GB_BOX_WRAP_FIELD:
    case GB_BOX_ELIDABLE_FIELD: {
        unsigned mask = field == GB_BOX_WRAP_FIELD ? GB_BOX_WRAP : GB_BOX_ELIDABLE;
        to->style.flags = (uint8_t)((to->style.flags & ~mask) | (from->style.flags & mask));
        break;
    }
    case GB_BOX_BORDER_TOP_WIDTH:
    case GB_BOX_BORDER_RIGHT_WIDTH:
    case GB_BOX_BORDER_BOTTOM_WIDTH:
    case GB_BOX_BORDER_LEFT_WIDTH:
        to->ext.border[field - GB_BOX_BORDER_TOP_WIDTH] =
            from->ext.border[field - GB_BOX_BORDER_TOP_WIDTH];
        break;
    case GB_BOX_COLUMNS_FIELD:
        to->ext.grid_cols = from->ext.grid_cols;
        to->ext.col_count = from->ext.col_count;
        memcpy(to->ext.cols, from->ext.cols, sizeof(to->ext.cols));
        break;
    case GB_BOX_ROWS_FIELD:
        to->ext.grid_rows = from->ext.grid_rows;
        to->ext.row_count = from->ext.row_count;
        memcpy(to->ext.rows, from->ext.rows, sizeof(to->ext.rows));
        break;
    case GB_BOX_SCROLL_X_FIELD:
        to->ext.scroll[0] = from->ext.scroll[0];
        break;
    case GB_BOX_SCROLL_Y_FIELD:
        to->ext.scroll[1] = from->ext.scroll[1];
        break;
    case GB_BOX_FIREWALL_FIELD:
        to->style.firewall = from->style.firewall;
        break;
    case GB_BOX_HYSTERESIS_FIELD:
        to->style.hysteresis = from->style.hysteresis;
        break;
    case GB_BOX_GLASS_FIELD:
    case GB_BOX_FOLLOWER_FIELD: {
        uint8_t bit =
            field == GB_BOX_GLASS_FIELD ? GB_BOX_GLASS | GB_BOX_GLASS_ROUNDED : GB_BOX_FOLLOWER;
        to->style.flags = (uint8_t)((to->style.flags & ~bit) | (from->style.flags & bit));
        break;
    }
    case GB_BOX_FOLLOWER_TAU_FIELD:
        to->style.follower_tau = from->style.follower_tau;
        break;
    default:
        abort();
    }
}
int gb_box_prepare(struct gb_box_profile *out, const struct gb_style_reader *reader,
                   const struct gb_box_profile *parent, size_t budget, struct gb_style_error *error)
{
    if (!out || !reader || !reader->property || !reader->get)
        return -EINVAL;
    if (error)
        *error = (struct gb_style_error){};
    struct gb_box_profile result = gb_box_profile_default();
    struct gb_box_profile defaults = result;
    uint32_t ranks[GB_BOX_FIELD_COUNT] = {};
    uint8_t specificity[GB_BOX_FIELD_COUNT] = {};
    bool seen[GB_BOX_FIELD_COUNT] = {};
    struct box_parser parser = {.budget = budget};
    int r = 0;
    for (uint32_t i = 0; !r && i < reader->properties; ++i) {
        struct gb_style_value property;
        r = reader->property(reader->context, i, &property, error);
        if (r)
            break;
        int code = box_field(property.value.key);
        if (code < 0)
            continue;
        unsigned fields[4], count = 1;
        uint8_t specific = code < GB_BOX_FIELD_COUNT ? 1 : 0;
        if (code == BOX_PADDING || code == BOX_MARGIN || code == BOX_BORDER_WIDTH) {
            count = 4;
            unsigned first = code == BOX_PADDING  ? (unsigned)GB_BOX_PADDING_TOP
                             : code == BOX_MARGIN ? (unsigned)GB_BOX_MARGIN_TOP
                                                  : (unsigned)GB_BOX_BORDER_TOP_WIDTH;
            for (unsigned j = 0; j < 4; ++j)
                fields[j] = first + j;
        } else if (code == BOX_GAP) {
            count = 2;
            fields[0] = GB_BOX_ROW_GAP;
            fields[1] = GB_BOX_COLUMN_GAP;
        } else
            fields[0] = (unsigned)code;
        int control;
        r = box_control(reader, property, &control, error);
        struct gb_box_profile candidate = result;
        uint32_t actual[4] = {property.resolved, property.resolved, property.resolved,
                              property.resolved};
        uint32_t failed_value = property.resolved;
        if (!r && control) {
            const struct gb_box_profile *source = control == 1 && parent ? parent : &defaults;
            for (unsigned j = 0; j < count; ++j)
                box_copy_field(&candidate, source, fields[j]);
        } else if (!r && fields[0] >= GB_BOX_BORDER_TOP_WIDTH &&
                   fields[0] <= GB_BOX_BORDER_LEFT_WIDTH) {
            struct gb_style_value components[4];
            uint32_t n = 1;
            if (!specific && property.value.kind == GB_CONFIG_ARRAY) {
                n = property.value.children.count;
                if (!n || n > count)
                    r = -EINVAL;
                for (uint32_t j = 0; !r && j < n; ++j)
                    r = reader->get(reader->context, property.value.children.first + j,
                                    &components[j], error);
            } else
                components[0] = property;
            for (unsigned j = 0; !r && j < count; ++j) {
                unsigned source = n == 1 ? 0 : n == 2 ? j % 2 : n == 3 && j == 3 ? 1 : j;
                double px;
                r = box_px_value(&parser, reader, components[source], &px, &actual[j], error);
                failed_value = actual[j];
                if (!r)
                    candidate.ext.border[fields[j] - GB_BOX_BORDER_TOP_WIDTH] = px;
            }
        } else if (!r &&
                   (fields[0] == GB_BOX_SCROLL_X_FIELD || fields[0] == GB_BOX_SCROLL_Y_FIELD)) {
            double px;
            r = box_px_value(&parser, reader, property, &px, &actual[0], error);
            failed_value = actual[0];
            if (!r)
                candidate.ext.scroll[fields[0] - GB_BOX_SCROLL_X_FIELD] = px;
        } else if (!r && fields[0] == GB_BOX_COLUMNS_FIELD) {
            r = box_grid_template(&parser, reader, property, &candidate.ext.grid_cols,
                                  &candidate.ext.col_count, candidate.ext.cols, &failed_value,
                                  error);
            actual[0] = failed_value;
        } else if (!r && fields[0] == GB_BOX_ROWS_FIELD) {
            r = box_grid_template(&parser, reader, property, &candidate.ext.grid_rows,
                                  &candidate.ext.row_count, candidate.ext.rows, &failed_value,
                                  error);
            actual[0] = failed_value;
        } else if (!r && fields[0] == GB_BOX_FIREWALL_FIELD) {
            static const char *const firewalls[] = {"none", "fixed", "tabular", "hysteresis"};
            uint8_t fw = 0;
            r = box_choice(property.value, firewalls, 4, &fw);
            if (!r)
                candidate.style.firewall = (enum gb_box_firewall)fw;
        } else if (!r && fields[0] == GB_BOX_HYSTERESIS_FIELD) {
            double px;
            r = box_px_value(&parser, reader, property, &px, &actual[0], error);
            failed_value = actual[0];
            if (!r)
                candidate.style.hysteresis = px;
        } else if (!r && fields[0] == GB_BOX_GLASS_FIELD) {
            struct gb_bytes v = property.value.text;
            uint8_t flags = 0;
            if (property.value.kind != GB_CONFIG_STRING)
                r = -EINVAL;
            else if (box_equal(v, "capsule"))
                flags = GB_BOX_GLASS;
            else if (box_equal(v, "rounded"))
                flags = GB_BOX_GLASS | GB_BOX_GLASS_ROUNDED;
            else if (!box_equal(v, "none"))
                r = -EINVAL;
            candidate.style.flags =
                (uint8_t)((candidate.style.flags & ~(GB_BOX_GLASS | GB_BOX_GLASS_ROUNDED)) | flags);
        } else if (!r && fields[0] == GB_BOX_FOLLOWER_FIELD) {
            uint8_t bit = GB_BOX_FOLLOWER;
            if (property.value.kind != GB_CONFIG_BOOL)
                r = -EINVAL;
            else
                candidate.style.flags =
                    (uint8_t)((candidate.style.flags & ~bit) | (property.value.bits ? bit : 0));
        } else if (!r && fields[0] == GB_BOX_FOLLOWER_TAU_FIELD) {
            double ms;
            r = box_ms_positive_value(&parser, reader, property, &ms, &actual[0], error);
            failed_value = actual[0];
            if (!r)
                candidate.style.follower_tau = ms;
        } else if (!r && fields[0] >= GB_BOX_LENGTH_COUNT) {
            r = box_scalar(&candidate.style, fields[0], property.value);
        } else if (!r) {
            struct gb_style_value components[4];
            uint32_t n = 1;
            if (!specific && property.value.kind == GB_CONFIG_ARRAY) {
                n = property.value.children.count;
                if (!n || n > count)
                    r = -EINVAL;
                for (uint32_t j = 0; !r && j < n; ++j)
                    r = reader->get(reader->context, property.value.children.first + j,
                                    &components[j], error);
            } else
                components[0] = property;
            for (unsigned j = 0; !r && j < count; ++j) {
                unsigned source = n == 1 ? 0 : n == 2 ? j % 2 : n == 3 && j == 3 ? 1 : j;
                struct gb_box_length length;
                r = box_length(&parser, reader, components[source], fields[j], &length, &actual[j],
                               error);
                failed_value = actual[j];
                if (!r)
                    box_set_length(&candidate.style, fields[j], length);
            }
        }
        if (r) {
            if (!error || !error->error)
                box_fail(error, r, property.usage, failed_value);
            break;
        }
        for (unsigned j = 0; j < count; ++j) {
            unsigned field = fields[j];
            if (!seen[field] || property.precedence > ranks[field] ||
                (property.precedence == ranks[field] && specific >= specificity[field])) {
                box_copy_field(&result, &candidate, field);
                result.origins[field] = (struct gb_box_origin){property.usage, actual[j]};
                ranks[field] = property.precedence;
                specificity[field] = specific;
                seen[field] = true;
            }
        }
    }
    if (parser.locale)
        freelocale(parser.locale);
    if (r)
        return r;
    for (unsigned axis = 0; axis < 2; ++axis) {
        struct gb_box_length minimum =
            gb_box_length_get(&result.style, (enum gb_box_length_slot)(GB_BOX_MIN_WIDTH + axis));
        struct gb_box_length maximum =
            gb_box_length_get(&result.style, (enum gb_box_length_slot)(GB_BOX_MAX_WIDTH + axis));
        bool minimum_constant =
            minimum.unit == GB_BOX_PX || (minimum.unit == GB_BOX_PERCENT && minimum.value == 0);
        bool maximum_constant =
            maximum.unit == GB_BOX_PX || (maximum.unit == GB_BOX_PERCENT && maximum.value == 0);
        bool comparable = minimum_constant && maximum_constant;
        if (comparable && minimum.value > maximum.value)
            return box_fail(error, -EINVAL, result.origins[GB_BOX_MAX_WIDTH + axis].usage,
                            result.origins[GB_BOX_MIN_WIDTH + axis].value);
        unsigned before = axis ? GB_BOX_PADDING_TOP : GB_BOX_PADDING_LEFT;
        unsigned after = axis ? GB_BOX_PADDING_BOTTOM : GB_BOX_PADDING_RIGHT;
        unsigned b_before = axis ? GB_BOX_BORDER_TOP_WIDTH : GB_BOX_BORDER_LEFT_WIDTH;
        unsigned b_after = axis ? GB_BOX_BORDER_BOTTOM_WIDTH : GB_BOX_BORDER_RIGHT_WIDTH;
        struct gb_box_length a = gb_box_length_get(&result.style, (enum gb_box_length_slot)before);
        struct gb_box_length b = gb_box_length_get(&result.style, (enum gb_box_length_slot)after);
        bool a_constant = a.unit == GB_BOX_PX || (a.unit == GB_BOX_PERCENT && a.value == 0);
        bool b_constant = b.unit == GB_BOX_PX || (b.unit == GB_BOX_PERCENT && b.value == 0);
        if (a_constant && b_constant) {
            long double sum = (long double)a.value + (long double)b.value +
                              (long double)result.ext.border[axis ? 0 : 3] +
                              (long double)result.ext.border[axis ? 2 : 1];
            uint32_t value =
                result.origins[b_after].value != GB_SCHEMA_NONE    ? result.origins[b_after].value
                : result.origins[b_before].value != GB_SCHEMA_NONE ? result.origins[b_before].value
                : result.origins[after].value != GB_SCHEMA_NONE    ? result.origins[after].value
                                                                   : result.origins[before].value;
            uint32_t usage = result.origins[before].usage != GB_SCHEMA_NONE
                                 ? result.origins[before].usage
                                 : result.origins[b_before].usage;
            if (sum > (long double)DBL_MAX)
                return box_fail(error, -ERANGE, usage, value);
            if (maximum_constant && (double)sum > maximum.value) {
                return box_fail(error, -EINVAL, result.origins[GB_BOX_MAX_WIDTH + axis].usage,
                                value);
            }
        }
    }
    result.style.ext_tag = gb_box_ext_is_default(&result.ext) ? 0 : GB_BOX_EXT_MAGIC;
    *out = result;
    return 0;
}
