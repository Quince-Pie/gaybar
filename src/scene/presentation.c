#include "presentation.h"
#include "model/binding_program.h"
#include "protocol/utf8.h"
#include "render/protocol.h"
#include "worker/wire.h"
#include <errno.h>
#include <float.h>
#include <freebsd/tree.h>
#include <math.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum { CHUNK = 64 };
enum : uint16_t {
    STATE_HAS_HOVER = 1u << 0,
    STATE_HAS_ACTIVE = 1u << 1,
    STATE_HOVER_FG = 1u << 2,
    STATE_ACTIVE_FG = 1u << 3,
    STATE_INH_HOVER_FG = 1u << 4,
    STATE_INH_ACTIVE_FG = 1u << 5,
    STATE_HOVER_MARQUEE = 1u << 6,
    STATE_ACTIVE_MARQUEE = 1u << 7,
    STATE_INH_HOVER_MARQUEE = 1u << 8,
    STATE_INH_ACTIVE_MARQUEE = 1u << 9
};
struct visual_override {
    uint32_t background;
    struct gb_visual_style visual;
};
struct state_variants {
    struct visual_override hover, active, hover_active;
};
struct profile {
    const struct gb_text_style *font;
    uint32_t background;
    struct gb_visual_style visual;
    enum gb_semantic_role role;
    struct gb_bytes accessibility_id;
    struct gb_bytes label;
    uint32_t variant_index;
    uint16_t state_flags;
    uint8_t hover_fg_hops, active_fg_hops, hover_mq_hops, active_mq_hops;
};
struct style_item {
    RB_ENTRY(style_item) link;
    struct style_item *parent;
    uint64_t context, slot;
    struct profile value;
    struct state_variants variants;
    uint32_t usage, resolved, fg_origin_usage;
};
RB_HEAD(style_items, style_item);
struct provider_meta {
    uint64_t view, profile, projection;
    uint32_t source_slot;
    struct gb_provider_model_options options;
};
static int projection_order(const struct provider_meta *a, const struct provider_meta *b)
{
#define ORDER(field)                                                                               \
    if (a->field != b->field)                                                                      \
    return a->field < b->field ? -1 : 1
    ORDER(source_slot);
    ORDER(options.has_row_id);
    ORDER(options.row_id);
    ORDER(options.font_size);
    ORDER(options.cell_width);
    ORDER(options.line_height);
    ORDER(options.columns);
    ORDER(options.rows);
    ORDER(options.has_cursor);
    ORDER(options.cursor_row);
    ORDER(options.cursor_col);
#undef ORDER
    return 0;
}
static int projection_index_order(const void *left, const void *right, void *context)
{
    const struct provider_meta *meta = context;
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    int order = projection_order(&meta[a], &meta[b]);
    return order ? order : (a > b) - (a < b);
}
struct scroll_box {
    struct gb_box_style style;
    struct gb_box_ext ext;
};
static_assert(offsetof(struct scroll_box, ext) == sizeof(struct gb_box_style));
struct scroll_override {
    double x, y;
};
struct follower_meta {
    uint64_t box_node, parent_box, view_node;
    uint32_t tau_usec, pad;
};
/* The source view, physical box and sibling context are fixed by this program.
 * The wire follower ordinal has 32 bits even when topology indices need 64. */
struct narrow_follower {
    uint32_t box_node, tau_usec;
};
struct follower_group {
    uint32_t first;
    uint8_t bits[sizeof(uint64_t)];
};
static_assert(sizeof(struct follower_group) == 12);
struct gb_presentation_program {
    struct gb_box_tree *tree;
    struct gb_view_program *view;
    struct gb_layout_input input;
    const struct gb_view_node *nodes;
    const uint64_t *content_views;
    struct profile *profiles;
    struct state_variants *variants;
    const struct gb_box_style **boxes;
    void *id_table;
    void *node_data, *content_profiles, *image_contents, *anchor_contents;
    void *stateful_boxes;
    struct provider_meta *provider_meta;
    uint64_t *scroll_nodes, *scroll_views;
    void *scroll_profiles;
    void *followers;
    uint64_t id_mask, semantic_count, stateful_count;
    uint32_t follower_count, follower_groups;
    uint64_t anchors, providers, scrollables, variant_count;
    uint64_t contents, images, profile_count, box_count;
    size_t references, allocation;
    uint32_t max_sources, max_cells;
    bool wide, id_wide, interactive, text_actions, has_pointer_states;
};
struct build {
    struct gb_presentation_program *program;
    const struct gb_style_sheet *sheet;
    struct style_items items;
    struct style_item *blocks[64];
    uint64_t count;
    size_t used, budget;
};
static int fail(struct gb_style_error *error, int code, uint32_t usage, uint32_t value)
{
    if (error)
        *error = (struct gb_style_error){code, usage, value};
    return code;
}
static int order(const struct style_item *a, const struct style_item *b)
{
    return (a->context > b->context) - (a->context < b->context);
}
RB_GENERATE_STATIC(style_items, style_item, link, order)
static int build_allocate(struct build *b, size_t bytes, void **out)
{
    if (bytes > b->budget - b->used)
        return -ENOSPC;
    void *p = bytes ? malloc(bytes) : nullptr;
    if (bytes && !p)
        return -ENOMEM;
    b->used += bytes;
    *out = p;
    return 0;
}
static struct style_item *find(struct build *b, uint64_t context)
{
    struct style_item key = {.context = context};
    return RB_FIND(style_items, &b->items, &key);
}
static int collect(struct build *b, uint64_t context)
{
    struct style_item *child = nullptr;
    while (context != UINT64_MAX) {
        struct style_item *item = find(b, context);
        if (item) {
            if (child)
                child->parent = item;
            return 0;
        }
        if (b->count == UINT64_MAX || context >= gb_style_sheet_context_count(b->sheet))
            return -EOVERFLOW;
        unsigned block = stdc_bit_width(b->count + 1) - 1;
        uint64_t capacity = UINT64_C(1) << block, first = capacity - 1;
        if (b->count == first) {
            size_t bytes;
            if (capacity > SIZE_MAX || ckd_mul(&bytes, (size_t)capacity, sizeof(*item)))
                return -EOVERFLOW;
            int r = build_allocate(b, bytes, (void **)&b->blocks[block]);
            if (r)
                return r;
        }
        item = b->blocks[block] + (b->count - first);
        *item = (struct style_item){
            .context = context,
            .slot = b->count++,
            .value = {.visual = gb_visual_style_default(), .variant_index = UINT32_MAX},
            .usage = GB_SCHEMA_NONE,
            .resolved = GB_SCHEMA_NONE,
            .fg_origin_usage = GB_SCHEMA_NONE};
        if (child)
            child->parent = item;
        if (RB_INSERT(style_items, &b->items, item))
            abort();
        uint64_t parent = gb_style_sheet_context_parent(b->sheet, context);
        if (parent != UINT64_MAX && parent >= context)
            return -EPROTO;
        context = parent;
        child = item;
    }
    return 0;
}
static bool name_is(struct gb_bytes bytes, const char *name)
{
    size_t n = strlen(name);
    return bytes.length == n && (!n || !memcmp(bytes.data, name, n));
}
static bool ascii_ieq(struct gb_bytes b, const char *lit)
{
    size_t n = strlen(lit);
    if (b.length != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = b.data[i];
        if (c >= 'A' && c <= 'Z')
            c = (uint8_t)(c + ('a' - 'A'));
        if (c != (uint8_t)lit[i])
            return false;
    }
    return true;
}
static void trim_ws(struct gb_bytes *s)
{
    while (s->length &&
           (s->data[0] == ' ' || s->data[0] == '\t' || s->data[0] == '\n' || s->data[0] == '\r')) {
        ++s->data;
        --s->length;
    }
    while (s->length) {
        uint8_t c = s->data[s->length - 1];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            --s->length;
        else
            break;
    }
}
static bool parse_num_c(struct gb_bytes *s, double *out)
{
    trim_ws(s);
    if (!s->length)
        return false;
    size_t i = 0;
    if (s->data[i] == '+' || s->data[i] == '-')
        ++i;
    bool digits = false;
    double val = 0.0;
    while (i < s->length && s->data[i] >= '0' && s->data[i] <= '9') {
        digits = true;
        val = val * 10.0 + (double)(s->data[i++] - '0');
    }
    if (i < s->length && s->data[i] == '.') {
        ++i;
        double place = 0.1;
        while (i < s->length && s->data[i] >= '0' && s->data[i] <= '9') {
            digits = true;
            val += (double)(s->data[i++] - '0') * place;
            place *= 0.1;
        }
    }
    if (!digits)
        return false;
    if (s->data[0] == '-')
        val = -val;
    if (!isfinite(val))
        return false;
    s->data += i;
    s->length -= (uint32_t)i;
    *out = val;
    return true;
}
static int check_control(const struct gb_style_reader *reader, struct gb_style_value value,
                         int *mode, struct gb_style_error *error)
{
    *mode = 0;
    if (value.value.kind != GB_CONFIG_TABLE || value.value.children.count != 1)
        return 0;
    struct gb_style_value control;
    int r = reader->get(reader->context, value.value.children.first, &control, error);
    if (r)
        return r;
    if (name_is(control.value.key, "inherit") || name_is(control.value.key, "initial") ||
        name_is(control.value.key, "unset")) {
        if (control.value.kind != GB_CONFIG_BOOL || !control.value.bits)
            return fail(error, -EINVAL, value.usage, control.resolved);
        *mode = name_is(control.value.key, "inherit") ? 1 : 2;
        return 0;
    }
    return 0;
}
static bool config_as_f64(struct gb_config_value v, double *out)
{
    if (v.kind == GB_CONFIG_I64) {
        int64_t iv;
        memcpy(&iv, &v.bits, sizeof(iv));
        *out = (double)iv;
        return true;
    }
    if (v.kind == GB_CONFIG_U64) {
        *out = (double)v.bits;
        return true;
    }
    if (v.kind == GB_CONFIG_F64) {
        double fv;
        memcpy(&fv, &v.bits, sizeof(fv));
        *out = fv;
        return true;
    }
    return false;
}
static int parse_nonneg_scalar(struct gb_config_value v, float *out)
{
    double x = 0.0;
    if (!config_as_f64(v, &x) || !isfinite(x) || x < 0.0 || x > (double)FLT_MAX)
        return -EINVAL;
    *out = (float)x;
    return 0;
}
static int parse_signed_scalar(struct gb_config_value v, float *out)
{
    double x = 0.0;
    if (!config_as_f64(v, &x) || !isfinite(x) || fabs(x) > (double)FLT_MAX)
        return -EINVAL;
    *out = (float)x;
    return 0;
}
/* Split top-level comma-separated arguments respecting nested parentheses. */
static uint32_t split_top_commas(struct gb_bytes s, struct gb_bytes parts[12])
{
    uint32_t count = 0, depth = 0, start = 0;
    for (uint32_t i = 0; i < s.length; ++i) {
        if (s.data[i] == '(')
            ++depth;
        else if (s.data[i] == ')') {
            if (!depth)
                return 0;
            --depth;
        } else if (s.data[i] == ',' && !depth) {
            if (count == 12)
                return 0;
            parts[count] = (struct gb_bytes){s.data + start, i - start};
            trim_ws(&parts[count]);
            if (!parts[count].length)
                return 0;
            ++count;
            start = i + 1;
        }
    }
    if (depth || count == 12)
        return 0;
    parts[count] = (struct gb_bytes){s.data + start, s.length - start};
    trim_ws(&parts[count]);
    return parts[count].length ? count + 1 : 0;
}
static int parse_linear_gradient(struct gb_bytes text, struct gb_visual_style *vis)
{
    trim_ws(&text);
    if (text.length < 18 || text.data[text.length - 1] != ')')
        return -EINVAL;
    struct gb_bytes prefix = {text.data, 16};
    if (!ascii_ieq(prefix, "linear-gradient("))
        return -EINVAL;
    struct gb_bytes inner = {text.data + 16, text.length - 17};
    struct gb_bytes args[12];
    uint32_t argc = split_top_commas(inner, args);
    if (argc < 2)
        return -EINVAL;
    double pi = 3.14159265358979323846;
    float angle = (float)pi; /* Default: to bottom = 180deg = pi rad. */
    uint32_t first_stop = 0;
    struct gb_bytes a0 = args[0];
    if (a0.length >= 3 && ascii_ieq((struct gb_bytes){a0.data, 3}, "to ")) {
        struct gb_bytes dir = {a0.data + 3, a0.length - 3};
        trim_ws(&dir);
        if (ascii_ieq(dir, "top"))
            angle = 0.0f;
        else if (ascii_ieq(dir, "right"))
            angle = (float)(pi * 0.5);
        else if (ascii_ieq(dir, "bottom"))
            angle = (float)pi;
        else if (ascii_ieq(dir, "left"))
            angle = (float)(pi * 1.5);
        else if (ascii_ieq(dir, "top right") || ascii_ieq(dir, "right top"))
            angle = (float)(pi * 0.25);
        else if (ascii_ieq(dir, "bottom right") || ascii_ieq(dir, "right bottom"))
            angle = (float)(pi * 0.75);
        else if (ascii_ieq(dir, "bottom left") || ascii_ieq(dir, "left bottom"))
            angle = (float)(pi * 1.25);
        else if (ascii_ieq(dir, "top left") || ascii_ieq(dir, "left top"))
            angle = (float)(pi * 1.75);
        else
            return -EINVAL;
        first_stop = 1;
    } else {
        struct gb_bytes probe = a0;
        double deg = 0;
        if (parse_num_c(&probe, &deg)) {
            if (ascii_ieq(probe, "deg")) {
                angle = (float)(deg * (pi / 180.0));
                first_stop = 1;
            } else if (ascii_ieq(probe, "rad")) {
                angle = (float)deg;
                first_stop = 1;
            } else if (ascii_ieq(probe, "turn")) {
                angle = (float)(deg * 2.0 * pi);
                first_stop = 1;
            } else if (ascii_ieq(probe, "grad")) {
                angle = (float)(deg * (pi / 200.0));
                first_stop = 1;
            }
        }
    }
    uint32_t stops = argc - first_stop;
    if (stops < 2 || stops > GB_MAX_GRADIENT_STOPS)
        return -EINVAL;
    bool has_pos[GB_MAX_GRADIENT_STOPS] = {false};
    struct gb_gradient_stop parsed[GB_MAX_GRADIENT_STOPS] = {0};
    for (uint32_t i = 0; i < stops; ++i) {
        struct gb_bytes st = args[first_stop + i];
        trim_ws(&st);
        /* Optional trailing percentage stop position after top-level space. */
        uint32_t split = st.length, depth = 0;
        for (uint32_t j = 0; j < st.length; ++j) {
            if (st.data[j] == '(')
                ++depth;
            else if (st.data[j] == ')' && depth)
                --depth;
            else if (!depth && (st.data[j] == ' ' || st.data[j] == '\t'))
                split = j;
        }
        struct gb_bytes color_part = st;
        if (split < st.length) {
            struct gb_bytes tail = {st.data + split, st.length - split};
            double pct = 0;
            if (parse_num_c(&tail, &pct) && tail.length == 1 && tail.data[0] == '%') {
                if (pct < 0.0 || pct > 100.0)
                    return -ERANGE;
                parsed[i].offset = (float)(pct / 100.0);
                has_pos[i] = true;
                color_part = (struct gb_bytes){st.data, split};
                trim_ws(&color_part);
            }
        }
        struct gb_config_value cv = {.kind = GB_CONFIG_STRING, .text = color_part};
        uint32_t dummy_srgb;
        bool dummy_wide;
        int r = gb_style_linear_color(cv, &parsed[i].color, &dummy_srgb, &dummy_wide);
        if (r)
            return r;
    }
    if (!has_pos[0]) {
        parsed[0].offset = 0.0f;
        has_pos[0] = true;
    }
    if (!has_pos[stops - 1]) {
        parsed[stops - 1].offset = 1.0f;
        has_pos[stops - 1] = true;
    }
    uint32_t last = 0;
    for (uint32_t i = 1; i < stops; ++i) {
        if (!has_pos[i])
            continue;
        if (parsed[i].offset < parsed[last].offset)
            parsed[i].offset = parsed[last].offset;
        for (uint32_t k = last + 1; k < i; ++k) {
            float t = (float)(k - last) / (float)(i - last);
            parsed[k].offset = parsed[last].offset + t * (parsed[i].offset - parsed[last].offset);
        }
        last = i;
    }
    vis->gradient_angle_rad = angle;
    vis->gradient_count = (uint8_t)stops;
    memcpy(vis->gradient_stops, parsed, stops * sizeof(*parsed));
    vis->flags = (vis->flags & ~(uint32_t)GB_VISUAL_HAS_BG_LINEAR) | GB_VISUAL_HAS_GRADIENT;
    return 0;
}
static int parse_shadow_table(const struct gb_style_reader *reader, struct gb_style_value table,
                              struct gb_box_shadow_spec *out, struct gb_style_error *error)
{
    if (table.value.kind != GB_CONFIG_TABLE)
        return fail(error, -EINVAL, table.usage, table.resolved);
    struct gb_box_shadow_spec spec = {.color = {0.0f, 0.0f, 0.0f, 0.5f}};
    for (uint32_t i = 0; i < table.value.children.count; ++i) {
        struct gb_style_value m;
        int r = reader->get(reader->context, table.value.children.first + i, &m, error);
        if (r)
            return r;
        if (name_is(m.value.key, "x") || name_is(m.value.key, "offset_x")) {
            if (parse_signed_scalar(m.value, &spec.offset_x))
                return fail(error, -EINVAL, m.usage, m.resolved);
        } else if (name_is(m.value.key, "y") || name_is(m.value.key, "offset_y")) {
            if (parse_signed_scalar(m.value, &spec.offset_y))
                return fail(error, -EINVAL, m.usage, m.resolved);
        } else if (name_is(m.value.key, "blur") || name_is(m.value.key, "blur_radius")) {
            if (parse_nonneg_scalar(m.value, &spec.blur_radius))
                return fail(error, -EINVAL, m.usage, m.resolved);
        } else if (name_is(m.value.key, "spread")) {
            if (parse_signed_scalar(m.value, &spec.spread))
                return fail(error, -EINVAL, m.usage, m.resolved);
        } else if (name_is(m.value.key, "inset")) {
            if (m.value.kind != GB_CONFIG_BOOL)
                return fail(error, -EINVAL, m.usage, m.resolved);
            spec.inset = m.value.bits ? 1u : 0u;
        } else if (name_is(m.value.key, "color")) {
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(m.value, &spec.color, &srgb, &wide);
            if (r)
                return fail(error, r, m.usage, m.resolved);
        } else
            return fail(error, -EINVAL, m.usage, m.resolved);
    }
    *out = spec;
    return 0;
}
static int parse_shadow_string(struct gb_bytes s, struct gb_box_shadow_spec *out)
{
    trim_ws(&s);
    struct gb_box_shadow_spec spec = {.color = {0.0f, 0.0f, 0.0f, 0.5f}};
    if (s.length >= 6 && ascii_ieq((struct gb_bytes){s.data, 5}, "inset") &&
        (s.data[5] == ' ' || s.data[5] == '\t')) {
        spec.inset = 1u;
        s.data += 5;
        s.length -= 5;
        trim_ws(&s);
    }
    float nums[4] = {0};
    unsigned ncount = 0;
    while (ncount < 4 && s.length) {
        struct gb_bytes probe = s;
        double v = 0;
        if (!parse_num_c(&probe, &v))
            break;
        if (probe.length >= 2 && ascii_ieq((struct gb_bytes){probe.data, 2}, "px")) {
            probe.data += 2;
            probe.length -= 2;
        }
        if (probe.length && probe.data[0] != ' ' && probe.data[0] != '\t')
            break;
        nums[ncount++] = (float)v;
        s = probe;
        trim_ws(&s);
    }
    if (ncount < 2 || nums[2] < 0.0f)
        return -EINVAL;
    spec.offset_x = nums[0];
    spec.offset_y = nums[1];
    spec.blur_radius = nums[2];
    spec.spread = nums[3];
    if (s.length >= 5 && ascii_ieq((struct gb_bytes){s.data + s.length - 5, 5}, "inset") &&
        (s.length == 5 || s.data[s.length - 6] == ' ' || s.data[s.length - 6] == '\t')) {
        spec.inset = 1u;
        s.length -= 5;
        trim_ws(&s);
    }
    if (s.length) {
        struct gb_config_value cv = {.kind = GB_CONFIG_STRING, .text = s};
        uint32_t srgb;
        bool wide;
        int r = gb_style_linear_color(cv, &spec.color, &srgb, &wide);
        if (r)
            return r;
    }
    *out = spec;
    return 0;
}
static int parse_role(struct gb_bytes s, enum gb_semantic_role *out)
{
    static const char *const roles[GB_ROLE_COUNT] = {
        "none", "bar",      "group",   "button",      "label",      "image",
        "list", "listitem", "meter",   "progressbar", "scrollarea", "status",
        "tab",  "tablist",  "textbox", "toolbar",     "tooltip",    "widget"};
    for (unsigned i = 0; i < GB_ROLE_COUNT; ++i) {
        if (ascii_ieq(s, roles[i])) {
            *out = (enum gb_semantic_role)i;
            return 0;
        }
    }
    if (ascii_ieq(s, "scrollbar")) {
        *out = GB_ROLE_SCROLLAREA;
        return 0;
    }
    return -EINVAL;
}
static int parse_trans_prop_one(struct gb_bytes s, uint32_t *mask)
{
    trim_ws(&s);
    if (name_is(s, "none"))
        *mask = 0;
    else if (name_is(s, "all"))
        *mask |= GB_TRANS_ALL;
    else if (name_is(s, "background"))
        *mask |= GB_TRANS_BACKGROUND;
    else if (name_is(s, "opacity"))
        *mask |= GB_TRANS_OPACITY;
    else if (name_is(s, "border_color") || name_is(s, "border-color"))
        *mask |= GB_TRANS_BORDER_COLOR;
    else if (name_is(s, "border_radius") || name_is(s, "border-radius"))
        *mask |= GB_TRANS_BORDER_RADIUS;
    else if (name_is(s, "box_shadow") || name_is(s, "box-shadow"))
        *mask |= GB_TRANS_BOX_SHADOW;
    else if (name_is(s, "color") || name_is(s, "foreground"))
        *mask |= GB_TRANS_FOREGROUND;
    else
        return -EINVAL;
    return 0;
}
static int apply_visual_property(const struct gb_style_reader *reader, struct gb_style_value value,
                                 const struct profile *par, uint32_t *bg,
                                 struct gb_visual_style *vis, bool *set_fg, bool *set_marquee,
                                 bool subtable, struct gb_style_error *error)
{
    struct gb_bytes k = value.value.key;
    int ctrl = 0;
    int r = check_control(reader, value, &ctrl, error);
    if (r)
        return r;
    if (name_is(k, "background")) {
        if (value.value.kind == GB_CONFIG_TABLE) {
            if (!ctrl)
                return fail(error, -EINVAL, value.usage,
                            value.value.children.count ? value.value.children.first
                                                       : value.resolved);
            if (ctrl == 1 && par) {
                *bg = par->background;
                vis->background_linear = par->visual.background_linear;
                vis->gradient_angle_rad = par->visual.gradient_angle_rad;
                vis->gradient_count = par->visual.gradient_count;
                memcpy(vis->gradient_stops, par->visual.gradient_stops,
                       sizeof(par->visual.gradient_stops));
                vis->flags =
                    (vis->flags & ~(uint32_t)(GB_VISUAL_HAS_BG_LINEAR | GB_VISUAL_HAS_GRADIENT)) |
                    (par->visual.flags & (GB_VISUAL_HAS_BG_LINEAR | GB_VISUAL_HAS_GRADIENT));
            } else {
                *bg = 0;
                vis->gradient_count = 0;
                vis->flags &= ~(uint32_t)(GB_VISUAL_HAS_BG_LINEAR | GB_VISUAL_HAS_GRADIENT);
            }
        } else if (value.value.kind == GB_CONFIG_STRING && value.value.text.length >= 16 &&
                   ascii_ieq((struct gb_bytes){value.value.text.data, 16}, "linear-gradient(")) {
            *bg = 0;
            r = parse_linear_gradient(value.value.text, vis);
            if (r)
                return fail(error, r, value.usage, value.resolved);
        } else {
            struct gb_linear_color lin;
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(value.value, &lin, &srgb, &wide);
            if (r)
                return fail(error, r, value.usage, value.resolved);
            *bg = srgb;
            vis->background_linear = lin;
            vis->gradient_count = 0;
            vis->flags &= ~(uint32_t)GB_VISUAL_HAS_GRADIENT;
            if (wide)
                vis->flags |= GB_VISUAL_HAS_BG_LINEAR;
            else
                vis->flags &= ~(uint32_t)GB_VISUAL_HAS_BG_LINEAR;
        }
        return 1;
    }
    if (subtable && (name_is(k, "foreground") || name_is(k, "color"))) {
        if (ctrl) {
            vis->foreground_linear = ctrl == 1 && par
                                         ? par->visual.foreground_linear
                                         : (struct gb_linear_color){1.0f, 1.0f, 1.0f, 1.0f};
        } else {
            struct gb_linear_color lin;
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(value.value, &lin, &srgb, &wide);
            if (r)
                return fail(error, r, value.usage, value.resolved);
            vis->foreground_linear = lin;
        }
        vis->flags |= GB_VISUAL_HAS_FG_LINEAR;
        if (set_fg)
            *set_fg = true;
        return 1;
    }
    if (subtable && name_is(k, "decoration_color")) {
        if (ctrl) {
            vis->decoration_linear = ctrl == 1 && par
                                         ? par->visual.decoration_linear
                                         : (struct gb_linear_color){1.0f, 1.0f, 1.0f, 1.0f};
        } else {
            struct gb_linear_color lin;
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(value.value, &lin, &srgb, &wide);
            if (r)
                return fail(error, r, value.usage, value.resolved);
            vis->decoration_linear = lin;
        }
        vis->flags |= GB_VISUAL_HAS_DEC_LINEAR;
        return 1;
    }
    if (name_is(k, "opacity")) {
        if (ctrl)
            vis->opacity = ctrl == 1 && par ? par->visual.opacity : 1.0f;
        else {
            float op;
            if (parse_nonneg_scalar(value.value, &op) || op > 1.0f)
                return fail(error, -EINVAL, value.usage, value.resolved);
            vis->opacity = op;
        }
        return 1;
    }
    if (name_is(k, "border_radius") || name_is(k, "border_top_left_radius") ||
        name_is(k, "border_top_right_radius") || name_is(k, "border_bottom_right_radius") ||
        name_is(k, "border_bottom_left_radius")) {
        int corner = name_is(k, "border_top_left_radius")       ? 0
                     : name_is(k, "border_top_right_radius")    ? 1
                     : name_is(k, "border_bottom_right_radius") ? 2
                     : name_is(k, "border_bottom_left_radius")  ? 3
                                                                : -1;
        if (ctrl) {
            for (unsigned c = 0; c < 4; ++c)
                if (corner < 0 || (int)c == corner)
                    vis->border_radius[c] = ctrl == 1 && par ? par->visual.border_radius[c] : 0.0f;
        } else if (corner >= 0) {
            float rad;
            if (parse_nonneg_scalar(value.value, &rad))
                return fail(error, -EINVAL, value.usage, value.resolved);
            vis->border_radius[corner] = rad;
        } else if (value.value.kind == GB_CONFIG_ARRAY) {
            uint32_t cnt = value.value.children.count;
            if (cnt < 1 || cnt > 4)
                return fail(error, -EINVAL, value.usage, value.resolved);
            float vals[4] = {0};
            for (uint32_t c = 0; c < cnt; ++c) {
                struct gb_style_value elem;
                r = reader->get(reader->context, value.value.children.first + c, &elem, error);
                if (r)
                    return r;
                if (parse_nonneg_scalar(elem.value, &vals[c]))
                    return fail(error, -EINVAL, value.usage, elem.resolved);
            }
            vis->border_radius[0] = vals[0];
            vis->border_radius[1] = cnt >= 2 ? vals[1] : vals[0];
            vis->border_radius[2] = cnt >= 3 ? vals[2] : vals[0];
            vis->border_radius[3] = cnt == 4 ? vals[3] : (cnt >= 2 ? vals[1] : vals[0]);
        } else {
            float rad;
            if (parse_nonneg_scalar(value.value, &rad))
                return fail(error, -EINVAL, value.usage, value.resolved);
            for (unsigned c = 0; c < 4; ++c)
                vis->border_radius[c] = rad;
        }
        bool any_r = false;
        for (unsigned c = 0; c < 4; ++c)
            any_r |= vis->border_radius[c] > 0.0f;
        if (any_r)
            vis->flags |= GB_VISUAL_HAS_RADIUS;
        else
            vis->flags &= ~(uint32_t)GB_VISUAL_HAS_RADIUS;
        return 1;
    }
    if (name_is(k, "border_color") || name_is(k, "border_top_color") ||
        name_is(k, "border_right_color") || name_is(k, "border_bottom_color") ||
        name_is(k, "border_left_color")) {
        int side = name_is(k, "border_top_color")      ? 0
                   : name_is(k, "border_right_color")  ? 1
                   : name_is(k, "border_bottom_color") ? 2
                   : name_is(k, "border_left_color")   ? 3
                                                       : -1;
        if (ctrl) {
            for (unsigned c = 0; c < 4; ++c)
                if (side < 0 || (int)c == side)
                    vis->border_color[c] = ctrl == 1 && par ? par->visual.border_color[c]
                                                            : (struct gb_linear_color){0};
        } else if (side >= 0) {
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(value.value, &vis->border_color[side], &srgb, &wide);
            if (r)
                return fail(error, r, value.usage, value.resolved);
        } else if (value.value.kind == GB_CONFIG_ARRAY) {
            uint32_t cnt = value.value.children.count;
            if (cnt < 1 || cnt > 4)
                return fail(error, -EINVAL, value.usage, value.resolved);
            struct gb_linear_color cols[4] = {0};
            for (uint32_t c = 0; c < cnt; ++c) {
                struct gb_style_value elem;
                r = reader->get(reader->context, value.value.children.first + c, &elem, error);
                if (r)
                    return r;
                uint32_t srgb;
                bool wide;
                r = gb_style_linear_color(elem.value, &cols[c], &srgb, &wide);
                if (r)
                    return fail(error, r, value.usage, elem.resolved);
            }
            vis->border_color[0] = cols[0];
            vis->border_color[1] = cnt >= 2 ? cols[1] : cols[0];
            vis->border_color[2] = cnt >= 3 ? cols[2] : cols[0];
            vis->border_color[3] = cnt == 4 ? cols[3] : (cnt >= 2 ? cols[1] : cols[0]);
        } else {
            struct gb_linear_color col;
            uint32_t srgb;
            bool wide;
            r = gb_style_linear_color(value.value, &col, &srgb, &wide);
            if (r)
                return fail(error, r, value.usage, value.resolved);
            for (unsigned c = 0; c < 4; ++c)
                vis->border_color[c] = col;
        }
        return 1;
    }
    if (name_is(k, "box_shadow")) {
        if (ctrl) {
            if (ctrl == 1 && par) {
                vis->shadow_count = par->visual.shadow_count;
                memcpy(vis->shadows, par->visual.shadows, sizeof(par->visual.shadows));
            } else
                vis->shadow_count = 0;
        } else if (value.value.kind == GB_CONFIG_STRING) {
            if (ascii_ieq(value.value.text, "none"))
                vis->shadow_count = 0;
            else {
                struct gb_bytes parts[12];
                uint32_t cnt = split_top_commas(value.value.text, parts);
                if (cnt < 1 || cnt > GB_MAX_BOX_SHADOWS)
                    return fail(error, -EINVAL, value.usage, value.resolved);
                for (uint32_t s = 0; s < cnt; ++s) {
                    r = parse_shadow_string(parts[s], &vis->shadows[s]);
                    if (r)
                        return fail(error, r, value.usage, value.resolved);
                }
                vis->shadow_count = (uint8_t)cnt;
            }
        } else if (value.value.kind == GB_CONFIG_TABLE) {
            r = parse_shadow_table(reader, value, &vis->shadows[0], error);
            if (r)
                return r;
            vis->shadow_count = 1;
        } else if (value.value.kind == GB_CONFIG_ARRAY) {
            uint32_t cnt = value.value.children.count;
            if (cnt > GB_MAX_BOX_SHADOWS)
                return fail(error, -EINVAL, value.usage, value.resolved);
            for (uint32_t s = 0; s < cnt; ++s) {
                struct gb_style_value elem;
                r = reader->get(reader->context, value.value.children.first + s, &elem, error);
                if (r)
                    return r;
                if (elem.value.kind == GB_CONFIG_STRING) {
                    r = parse_shadow_string(elem.value.text, &vis->shadows[s]);
                    if (r)
                        return fail(error, r, value.usage, elem.resolved);
                } else {
                    r = parse_shadow_table(reader, elem, &vis->shadows[s], error);
                    if (r)
                        return r;
                }
            }
            vis->shadow_count = (uint8_t)cnt;
        } else
            return fail(error, -EINVAL, value.usage, value.resolved);
        if (vis->shadow_count)
            vis->flags |= GB_VISUAL_HAS_SHADOW;
        else
            vis->flags &= ~(uint32_t)GB_VISUAL_HAS_SHADOW;
        return 1;
    }
    if (name_is(k, "transition_duration")) {
        if (ctrl)
            vis->transition_duration_ns = ctrl == 1 && par ? par->visual.transition_duration_ns : 0;
        else if (value.value.kind == GB_CONFIG_I64 || value.value.kind == GB_CONFIG_U64 ||
                 value.value.kind == GB_CONFIG_F64) {
            float sec;
            if (parse_nonneg_scalar(value.value, &sec) || sec > 3600.0f)
                return fail(error, -EINVAL, value.usage, value.resolved);
            vis->transition_duration_ns = (uint64_t)llround((double)sec * 1e9);
        } else if (value.value.kind == GB_CONFIG_STRING) {
            struct gb_bytes s = value.value.text;
            double v = 0;
            if (!parse_num_c(&s, &v) || v < 0.0)
                return fail(error, -EINVAL, value.usage, value.resolved);
            double ns = ascii_ieq(s, "ms") ? v * 1e6 : ascii_ieq(s, "s") ? v * 1e9 : -1.0;
            if (ns < 0.0 || ns > 3.6e12)
                return fail(error, -EINVAL, value.usage, value.resolved);
            vis->transition_duration_ns = (uint64_t)llround(ns);
        } else
            return fail(error, -EINVAL, value.usage, value.resolved);
        return 1;
    }
    if (name_is(k, "transition_property")) {
        if (ctrl)
            vis->transition_mask = ctrl == 1 && par ? par->visual.transition_mask : GB_TRANS_ALL;
        else if (value.value.kind == GB_CONFIG_STRING) {
            uint32_t mask = 0;
            struct gb_bytes parts[12];
            uint32_t cnt = split_top_commas(value.value.text, parts);
            if (!cnt)
                return fail(error, -EINVAL, value.usage, value.resolved);
            for (uint32_t c = 0; c < cnt; ++c)
                if (parse_trans_prop_one(parts[c], &mask))
                    return fail(error, -EINVAL, value.usage, value.resolved);
            vis->transition_mask = mask;
        } else if (value.value.kind == GB_CONFIG_ARRAY) {
            uint32_t mask = 0;
            for (uint32_t c = 0; c < value.value.children.count; ++c) {
                struct gb_style_value elem;
                r = reader->get(reader->context, value.value.children.first + c, &elem, error);
                if (r)
                    return r;
                if (elem.value.kind != GB_CONFIG_STRING ||
                    parse_trans_prop_one(elem.value.text, &mask))
                    return fail(error, -EINVAL, value.usage, elem.resolved);
            }
            vis->transition_mask = mask;
        } else
            return fail(error, -EINVAL, value.usage, value.resolved);
        return 1;
    }
    if (name_is(k, "transition_timing") || name_is(k, "transition_easing")) {
        if (ctrl) {
            vis->transition_easing =
                ctrl == 1 && par ? par->visual.transition_easing : GB_EASE_DEFAULT;
            if (ctrl == 1 && par)
                memcpy(vis->transition_bezier, par->visual.transition_bezier,
                       sizeof(par->visual.transition_bezier));
        } else if (value.value.kind == GB_CONFIG_STRING) {
            struct gb_bytes s = value.value.text;
            trim_ws(&s);
            if (name_is(s, "ease"))
                vis->transition_easing = GB_EASE_DEFAULT;
            else if (name_is(s, "linear"))
                vis->transition_easing = GB_EASE_LINEAR;
            else if (name_is(s, "ease-in"))
                vis->transition_easing = GB_EASE_IN;
            else if (name_is(s, "ease-out"))
                vis->transition_easing = GB_EASE_OUT;
            else if (name_is(s, "ease-in-out"))
                vis->transition_easing = GB_EASE_IN_OUT;
            else if (s.length >= 15 && s.data[s.length - 1] == ')' &&
                     ascii_ieq((struct gb_bytes){s.data, 13}, "cubic-bezier(")) {
                struct gb_bytes inner = {s.data + 13, s.length - 14};
                struct gb_bytes pts[12];
                if (split_top_commas(inner, pts) != 4)
                    return fail(error, -EINVAL, value.usage, value.resolved);
                float bz[4] = {0};
                for (unsigned c = 0; c < 4; ++c) {
                    double v = 0;
                    if (!parse_num_c(&pts[c], &v) || pts[c].length)
                        return fail(error, -EINVAL, value.usage, value.resolved);
                    bz[c] = (float)v;
                }
                if (bz[0] < 0.0f || bz[0] > 1.0f || bz[2] < 0.0f || bz[2] > 1.0f)
                    return fail(error, -EINVAL, value.usage, value.resolved);
                vis->transition_easing = GB_EASE_CUBIC_BEZIER;
                memcpy(vis->transition_bezier, bz, sizeof(bz));
            } else
                return fail(error, -EINVAL, value.usage, value.resolved);
        } else
            return fail(error, -EINVAL, value.usage, value.resolved);
        return 1;
    }
    if (name_is(k, "marquee")) {
        if (ctrl) {
            if (ctrl == 1 && par && (par->visual.flags & GB_VISUAL_HAS_MARQUEE)) {
                vis->marquee_speed = par->visual.marquee_speed;
                vis->flags |= GB_VISUAL_HAS_MARQUEE;
            } else {
                vis->marquee_speed = 0.0f;
                vis->flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
            }
            if (set_marquee && (subtable || ctrl != 1))
                *set_marquee = true;
            return 1;
        }
        if (value.value.kind == GB_CONFIG_BOOL) {
            if (value.value.bits) {
                vis->marquee_speed = 48.0f;
                vis->flags |= GB_VISUAL_HAS_MARQUEE;
            } else {
                vis->marquee_speed = 0.0f;
                vis->flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
            }
        } else if (value.value.kind == GB_CONFIG_I64 || value.value.kind == GB_CONFIG_U64 ||
                   value.value.kind == GB_CONFIG_F64) {
            float spd = 0.0f;
            if (parse_nonneg_scalar(value.value, &spd) || spd > 2000.0f)
                return fail(error, -ERANGE, value.usage, value.resolved);
            vis->marquee_speed = spd;
            if (spd > 0.0f)
                vis->flags |= GB_VISUAL_HAS_MARQUEE;
            else
                vis->flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
        } else
            return fail(error, -EINVAL, value.usage, value.resolved);
        if (set_marquee)
            *set_marquee = true;
        return 1;
    }
    return 0;
}
static int apply_state_subtable(const struct gb_style_reader *reader, struct gb_style_value table,
                                const struct profile *par, struct visual_override *ovr,
                                bool *set_fg, bool *set_marquee, struct gb_style_error *error)
{
    for (uint32_t i = 0; i < table.value.children.count; ++i) {
        struct gb_style_value m;
        int r = reader->get(reader->context, table.value.children.first + i, &m, error);
        if (r)
            return r;
        r = apply_visual_property(reader, m, par, &ovr->background, &ovr->visual, set_fg,
                                  set_marquee, true, error);
        if (r < 0)
            return r;
        if (!r)
            return fail(error, -ENOTSUP, m.usage, m.resolved);
    }
    return 0;
}
static int compile_style(struct build *b, struct style_item *item, struct gb_style_error *error)
{
    struct gb_style_reader reader;
    int r = gb_style_sheet_context_reader(b->sheet, item->context, &reader);
    if (r)
        return r;
    const struct gb_typography *typo = gb_style_sheet_context_typography(b->sheet, item->context);
    item->value.font = gb_typography_style(typo);
    if (!item->value.font)
        return -EPROTO;
    bool fg_wide = false, dec_wide = false;
    gb_typography_linear_colors(typo, &item->value.visual.foreground_linear,
                                &item->value.visual.decoration_linear, &fg_wide, &dec_wide);
    if (fg_wide)
        item->value.visual.flags |= GB_VISUAL_HAS_FG_LINEAR;
    if (dec_wide)
        item->value.visual.flags |= GB_VISUAL_HAS_DEC_LINEAR;
    struct gb_typography_origin fg_orig = {GB_SCHEMA_NONE, GB_SCHEMA_NONE};
    (void)gb_typography_origin(typo, GB_TYPO_FOREGROUND, &fg_orig);
    item->fg_origin_usage = fg_orig.usage;
    bool has_hover = false, has_active = false, explicit_marquee = false;
    struct gb_style_value hover_val = {0}, active_val = {0};
    const struct profile *par = item->parent ? &item->parent->value : nullptr;
    if (par && (par->visual.flags & GB_VISUAL_HAS_MARQUEE)) {
        item->value.visual.marquee_speed = par->visual.marquee_speed;
        item->value.visual.flags |= GB_VISUAL_HAS_MARQUEE;
    }
    for (uint32_t i = 0; i < reader.properties; ++i) {
        struct gb_style_value value;
        r = reader.property(reader.context, i, &value, error);
        if (r)
            return r;
        struct gb_bytes k = value.value.key;
        if (gb_typography_property(k) || gb_box_property(k))
            continue;
        if (name_is(k, "hover")) {
            item->usage = value.usage;
            item->resolved = value.resolved;
            has_hover = true;
            hover_val = value;
            continue;
        }
        if (name_is(k, "active")) {
            item->usage = value.usage;
            item->resolved = value.resolved;
            has_active = true;
            active_val = value;
            continue;
        }
        int ctrl = 0;
        r = check_control(&reader, value, &ctrl, error);
        if (r)
            return r;
        if (name_is(k, "role")) {
            item->usage = value.usage;
            item->resolved = value.resolved;
            if (ctrl)
                item->value.role = ctrl == 1 && par ? par->role : GB_ROLE_NONE;
            else if (value.value.kind != GB_CONFIG_STRING ||
                     parse_role(value.value.text, &item->value.role))
                return fail(error, -EINVAL, value.usage, value.resolved);
        } else if (name_is(k, "label") || name_is(k, "aria_label")) {
            item->usage = value.usage;
            item->resolved = value.resolved;
            if (ctrl)
                item->value.label = ctrl == 1 && par ? par->label : (struct gb_bytes){0};
            else if (value.value.kind != GB_CONFIG_STRING)
                return fail(error, -EINVAL, value.usage, value.resolved);
            else if (value.value.text.length &&
                     gb_utf8_portable_prefix(value.value.text.data, value.value.text.length) !=
                         value.value.text.length)
                return fail(error, -EILSEQ, value.usage, value.resolved);
            else
                item->value.label =
                    value.value.text.length ? value.value.text : (struct gb_bytes){0};
        } else if (name_is(k, "accessibility_id")) {
            item->usage = value.usage;
            item->resolved = value.resolved;
            if (ctrl)
                item->value.accessibility_id =
                    ctrl == 1 && par ? par->accessibility_id : (struct gb_bytes){0};
            else if (value.value.kind != GB_CONFIG_STRING)
                return fail(error, -EINVAL, value.usage, value.resolved);
            else if (value.value.text.length &&
                     gb_utf8_portable_prefix(value.value.text.data, value.value.text.length) !=
                         value.value.text.length)
                return fail(error, -EILSEQ, value.usage, value.resolved);
            else
                item->value.accessibility_id =
                    value.value.text.length ? value.value.text : (struct gb_bytes){0};
        } else {
            item->usage = value.usage;
            item->resolved = value.resolved;
            r = apply_visual_property(&reader, value, par, &item->value.background,
                                      &item->value.visual, nullptr, &explicit_marquee, false,
                                      error);
            if (r < 0)
                return r;
            if (!r)
                return fail(error, -ENOTSUP, value.usage, value.resolved);
        }
    }
    struct visual_override base_ovr = {item->value.background, item->value.visual};
    struct visual_override h_ovr = base_ovr, a_ovr = base_ovr, ha_ovr = base_ovr;
    bool inherited_fg = item->parent && item->fg_origin_usage == item->parent->fg_origin_usage;
    if (inherited_fg && (par->state_flags & (STATE_HOVER_FG | STATE_INH_HOVER_FG)) &&
        par->hover_fg_hops < UINT8_MAX) {
        h_ovr.visual.foreground_linear = item->parent->variants.hover.visual.foreground_linear;
        h_ovr.visual.flags |= GB_VISUAL_HAS_FG_LINEAR;
        ha_ovr.visual.foreground_linear = h_ovr.visual.foreground_linear;
        ha_ovr.visual.flags |= GB_VISUAL_HAS_FG_LINEAR;
        item->value.state_flags |= STATE_INH_HOVER_FG;
        item->value.hover_fg_hops = (uint8_t)(par->hover_fg_hops + 1u);
    }
    if (inherited_fg && (par->state_flags & (STATE_ACTIVE_FG | STATE_INH_ACTIVE_FG)) &&
        par->active_fg_hops < UINT8_MAX) {
        a_ovr.visual.foreground_linear = item->parent->variants.active.visual.foreground_linear;
        a_ovr.visual.flags |= GB_VISUAL_HAS_FG_LINEAR;
        ha_ovr.visual.foreground_linear = a_ovr.visual.foreground_linear;
        ha_ovr.visual.flags |= GB_VISUAL_HAS_FG_LINEAR;
        item->value.state_flags |= STATE_INH_ACTIVE_FG;
        item->value.active_fg_hops = (uint8_t)(par->active_fg_hops + 1u);
    }
    bool inherited_mq = item->parent && !explicit_marquee;
    if (inherited_mq && (par->state_flags & (STATE_HOVER_MARQUEE | STATE_INH_HOVER_MARQUEE)) &&
        par->hover_mq_hops < UINT8_MAX) {
        float hspd = item->parent->variants.hover.visual.marquee_speed;
        h_ovr.visual.marquee_speed = hspd;
        ha_ovr.visual.marquee_speed = hspd;
        if (hspd > 0.0f) {
            h_ovr.visual.flags |= GB_VISUAL_HAS_MARQUEE;
            ha_ovr.visual.flags |= GB_VISUAL_HAS_MARQUEE;
        } else {
            h_ovr.visual.flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
            ha_ovr.visual.flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
        }
        item->value.state_flags |= STATE_INH_HOVER_MARQUEE;
        item->value.hover_mq_hops = (uint8_t)(par->hover_mq_hops + 1u);
    }
    if (inherited_mq && (par->state_flags & (STATE_ACTIVE_MARQUEE | STATE_INH_ACTIVE_MARQUEE)) &&
        par->active_mq_hops < UINT8_MAX) {
        float aspd = item->parent->variants.active.visual.marquee_speed;
        a_ovr.visual.marquee_speed = aspd;
        ha_ovr.visual.marquee_speed = aspd;
        if (aspd > 0.0f) {
            a_ovr.visual.flags |= GB_VISUAL_HAS_MARQUEE;
            ha_ovr.visual.flags |= GB_VISUAL_HAS_MARQUEE;
        } else {
            a_ovr.visual.flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
            ha_ovr.visual.flags &= ~(uint32_t)GB_VISUAL_HAS_MARQUEE;
        }
        item->value.state_flags |= STATE_INH_ACTIVE_MARQUEE;
        item->value.active_mq_hops = (uint8_t)(par->active_mq_hops + 1u);
    }
    if (has_hover) {
        if (hover_val.value.kind != GB_CONFIG_TABLE)
            return fail(error, -EINVAL, hover_val.usage, hover_val.resolved);
        int ctrl = 0;
        r = check_control(&reader, hover_val, &ctrl, error);
        if (r)
            return r;
        if (!ctrl) {
            bool h_fg = false, h_mq = false;
            r = apply_state_subtable(&reader, hover_val, par, &h_ovr, &h_fg, &h_mq, error);
            if (!r)
                r = apply_state_subtable(&reader, hover_val, par, &ha_ovr, nullptr, nullptr, error);
            if (r)
                return r;
            item->value.state_flags |= STATE_HAS_HOVER;
            if (h_fg) {
                item->value.state_flags =
                    (uint16_t)((item->value.state_flags & ~STATE_INH_HOVER_FG) | STATE_HOVER_FG);
                item->value.hover_fg_hops = 0;
            }
            if (h_mq) {
                item->value.state_flags =
                    (uint16_t)((item->value.state_flags & ~STATE_INH_HOVER_MARQUEE) |
                               STATE_HOVER_MARQUEE);
                item->value.hover_mq_hops = 0;
            }
        } else if (ctrl == 1 && item->parent && (par->state_flags & STATE_HAS_HOVER)) {
            h_ovr = item->parent->variants.hover;
            ha_ovr = h_ovr;
            item->value.state_flags |=
                STATE_HAS_HOVER | (par->state_flags & (STATE_HOVER_FG | STATE_HOVER_MARQUEE));
            item->value.hover_fg_hops = 0;
            item->value.hover_mq_hops = 0;
        }
    }
    if (has_active) {
        if (active_val.value.kind != GB_CONFIG_TABLE)
            return fail(error, -EINVAL, active_val.usage, active_val.resolved);
        int ctrl = 0;
        r = check_control(&reader, active_val, &ctrl, error);
        if (r)
            return r;
        if (!ctrl) {
            bool a_fg = false, a_mq = false;
            r = apply_state_subtable(&reader, active_val, par, &a_ovr, &a_fg, &a_mq, error);
            if (!r)
                r = apply_state_subtable(&reader, active_val, par, &ha_ovr, nullptr, nullptr,
                                         error);
            if (r)
                return r;
            item->value.state_flags |= STATE_HAS_ACTIVE;
            if (a_fg) {
                item->value.state_flags =
                    (uint16_t)((item->value.state_flags & ~STATE_INH_ACTIVE_FG) | STATE_ACTIVE_FG);
                item->value.active_fg_hops = 0;
            }
            if (a_mq) {
                item->value.state_flags =
                    (uint16_t)((item->value.state_flags & ~STATE_INH_ACTIVE_MARQUEE) |
                               STATE_ACTIVE_MARQUEE);
                item->value.active_mq_hops = 0;
            }
        } else if (ctrl == 1 && item->parent && (par->state_flags & STATE_HAS_ACTIVE)) {
            a_ovr = item->parent->variants.active;
            ha_ovr = item->parent->variants.hover_active;
            item->value.state_flags |=
                STATE_HAS_ACTIVE | (par->state_flags & (STATE_ACTIVE_FG | STATE_ACTIVE_MARQUEE));
            item->value.active_fg_hops = 0;
            item->value.active_mq_hops = 0;
        }
    }
    item->variants = (struct state_variants){h_ovr, a_ovr, ha_ovr};
    return 0;
}
static uint64_t index_at(const void *data, uint64_t index, bool wide)
{
    return wide ? ((const uint64_t *)data)[index] : ((const uint32_t *)data)[index];
}
static void index_put(void *data, uint64_t index, bool wide, uint64_t value)
{
    if (wide)
        ((uint64_t *)data)[index] = value;
    else
        ((uint32_t *)data)[index] = (uint32_t)value;
}
static inline uint64_t identity_hash(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}
static bool profile_has_semantic(const struct profile *prof)
{
    return prof->role != GB_ROLE_NONE || prof->accessibility_id.length || prof->label.length;
}
static_assert(sizeof(struct gb_visual_style) == GB_RENDER_PATCH_VISUAL_BYTES);
static uint64_t box_profile_index(const struct gb_presentation_program *p, uint64_t box_node)
{
    uint8_t kind = p->input.kinds[box_node] & GB_LAYOUT_KIND_MASK;
    uint64_t data = index_at(p->node_data, box_node, p->wide);
    if (kind == GB_VIEW_TEXT)
        return index_at(p->content_profiles, data, p->wide);
    if (kind == GB_VIEW_PROVIDER)
        return p->provider_meta[data].profile;
    if (kind == GB_VIEW_IMAGE)
        return index_at(p->content_profiles, index_at(p->image_contents, data, p->wide), p->wide);
    return data;
}
static struct follower_meta follower_at(const struct gb_presentation_program *p, uint64_t slot)
{
    if (p->input.wide)
        return ((const struct follower_meta *)p->followers)[slot];
    const struct narrow_follower *rows = p->followers;
    const struct narrow_follower row = rows[slot];
    return (struct follower_meta){
        .box_node = row.box_node,
        .parent_box = row.box_node
                          ? row.box_node - ((const uint32_t *)p->input.parents)[row.box_node]
                          : UINT64_MAX,
        .view_node = ((const uint32_t *)p->input.sources)[row.box_node],
        .tau_usec = row.tau_usec};
}
static struct follower_group *follower_groups(const struct gb_presentation_program *p)
{
    return (struct follower_group *)((struct narrow_follower *)p->followers + p->follower_count);
}
static uint32_t follower_tau_usec(double tau_ms)
{
    if (!isfinite(tau_ms) || tau_ms <= 0.0)
        return 45000u;
    double us = tau_ms * 1000.0;
    if (!isfinite(us) || us >= (double)UINT32_MAX)
        return UINT32_MAX;
    uint64_t rounded = (uint64_t)llround(us);
    return rounded ? (uint32_t)rounded : 1u;
}
static const struct gb_box_style *box_at(const void *owner, uint64_t index)
{
    const struct gb_presentation_program *p = owner;
    return index < p->box_count ? p->boxes[index] : nullptr;
}
static void program_acquire(void *owner)
{
    gb_presentation_program_acquire(owner);
}
static void program_release(void *owner)
{
    gb_presentation_program_release(owner);
}
static void resolve_provider_meta(const struct gb_presentation_program *p,
                                  const struct gb_declarations *declarations, uint64_t view_node,
                                  struct provider_meta *out)
{
    *out = (struct provider_meta){.source_slot = UINT32_MAX};
    const struct gb_decl_node *def =
        gb_declarations_node(declarations, gb_view_node_definition(&p->nodes[view_node]));
    const struct gb_config *cfg = gb_declarations_input(declarations);
    if (def->widget.representation != GB_SCHEMA_NONE) {
        struct gb_config_value table;
        if (!gb_config_get(cfg, def->widget.representation, &table))
            out->source_slot =
                gb_view_program_model_slot(p->view, def->widget.provider, table.text);
    } else {
        const struct gb_bytes defaults[] = {GB_BYTES_LITERAL("widget"),
                                            GB_BYTES_LITERAL("console_spans"),
                                            GB_BYTES_LITERAL("subtree")};
        for (size_t i = 0; i < sizeof(defaults) / sizeof(*defaults); ++i) {
            out->source_slot =
                gb_view_program_model_slot(p->view, def->widget.provider, defaults[i]);
            if (out->source_slot != UINT32_MAX)
                break;
        }
    }
    if (def->widget.config != GB_SCHEMA_NONE) {
        uint32_t id;
        uint64_t value;
        struct gb_config_value v;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("row"), &id) &&
            !gb_config_u64(cfg, id, &out->options.row_id))
            out->options.has_row_id = true;
        double num = 0;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("font_size"), &id) &&
            !gb_config_get(cfg, id, &v) && config_as_f64(v, &num) && num > 0.0 &&
            num <= (double)FLT_MAX)
            out->options.font_size = (float)num;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("cell_width"), &id) &&
            !gb_config_get(cfg, id, &v) && config_as_f64(v, &num) && num > 0.0 &&
            num <= (double)FLT_MAX)
            out->options.cell_width = (float)num;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("line_height"), &id) &&
            !gb_config_get(cfg, id, &v) && config_as_f64(v, &num) && num > 0.0 &&
            num <= (double)FLT_MAX)
            out->options.line_height = (float)num;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("columns"), &id) &&
            !gb_config_u64(cfg, id, &value) && value <= UINT32_MAX)
            out->options.columns = (uint32_t)value;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("rows"), &id) &&
            !gb_config_u64(cfg, id, &value) && value <= UINT32_MAX)
            out->options.rows = (uint32_t)value;
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("cursor_row"), &id) &&
            !gb_config_u64(cfg, id, &value) && value <= UINT32_MAX) {
            out->options.cursor_row = (uint32_t)value;
            out->options.has_cursor = true;
        }
        if (!gb_config_find(cfg, def->widget.config, GB_BYTES_LITERAL("cursor_col"), &id) &&
            !gb_config_u64(cfg, id, &value) && value <= UINT32_MAX) {
            out->options.cursor_col = (uint32_t)value;
            out->options.has_cursor = true;
        }
    }
}
int gb_presentation_program_create(struct gb_presentation_program **out, struct gb_box_tree *tree,
                                   const struct gb_view_snapshot *snapshot, size_t budget,
                                   struct gb_style_error *error)
{
    if (error)
        *error = (struct gb_style_error){0};
    if (!out || !tree || !snapshot)
        return fail(error, -EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    const struct gb_style_sheet *sheet = gb_box_tree_styles(tree);
    const struct gb_view_topology *topology = gb_view_snapshot_topology(snapshot);
    if (gb_style_sheet_topology(sheet) != topology)
        return fail(error, -EXDEV, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    struct build b = {.sheet = sheet, .budget = budget};
    RB_INIT(&b.items);
    struct gb_presentation_program *p = nullptr;
    int r = build_allocate(&b, sizeof(*p), (void **)&p);
    if (r)
        return fail(error, r, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    *p = (struct gb_presentation_program){
        .tree = tree,
        .view = (struct gb_view_program *)gb_view_snapshot_program(snapshot),
        .references = 1,
        .nodes = gb_view_topology_nodes(topology)};
    p->interactive = gb_view_topology_has_actions(topology);
    b.program = p;
    gb_box_tree_acquire(tree);
    gb_view_program_acquire(p->view);
    p->content_views = gb_view_topology_contents(topology, &p->contents);
    r = gb_box_tree_input(tree, &p->input);
    p->box_count = gb_style_sheet_box_count(sheet);
    size_t lower, next;
    if (!r && (ckd_mul(&lower, p->input.count, 4) || ckd_mul(&next, p->contents, 4) ||
               ckd_add(&lower, lower, next) || ckd_mul(&next, p->box_count, sizeof(*p->boxes)) ||
               ckd_add(&lower, lower, next)))
        r = -EOVERFLOW;
    if (!r && lower > b.budget - b.used)
        r = -ENOSPC;
    const struct gb_declarations *declarations = gb_view_program_declarations(p->view);
    for (uint64_t i = 0; !r && i < gb_view_topology_count(topology); ++i) {
        r = collect(&b, gb_style_sheet_context(sheet, i));
        enum gb_view_kind vk = gb_view_node_kind(&p->nodes[i]);
        p->images += vk == GB_VIEW_IMAGE;
        p->providers += vk == GB_VIEW_PROVIDER;
        const struct gb_decl_node *def =
            gb_declarations_node(declarations, gb_view_node_definition(&p->nodes[i]));
        p->anchors += (def->flags & (GB_NODE_IME_END | GB_NODE_IME_CELL)) != 0;
        if (!p->text_actions && def->actions != GB_SCHEMA_NONE) {
            const struct gb_decl_action_group *group =
                gb_declarations_action_group(declarations, def->actions);
            p->text_actions =
                group->count &&
                gb_declarations_action(declarations, group->first + group->count - 1)->trigger ==
                    GB_TRIGGER_TEXT_COMMIT;
        }
    }
    struct style_item *item;
    if (!r)
        RB_FOREACH(item, style_items, &b.items)
    if ((r = compile_style(&b, item, error)))
        break;
    for (uint64_t i = 0; !r && i < gb_view_topology_count(topology); ++i) {
        if (gb_view_node_kind(&p->nodes[i]) != GB_VIEW_REPEAT)
            continue;
        struct gb_box_node box;
        r = gb_box_tree_node(tree, gb_box_tree_owner(tree, i), &box);
        item = find(&b, gb_style_sheet_context(sheet, i));
        if (!r && box.view != i && item->usage != GB_SCHEMA_NONE)
            r = fail(error, -ENOTSUP, item->usage, item->resolved);
    }
    if (!r)
        r = gb_box_tree_input(tree, &p->input);
    p->profile_count = b.count;
    p->box_count = gb_style_sheet_box_count(sheet);
    p->wide =
        p->profile_count > UINT32_MAX || p->contents > UINT32_MAX || p->providers > UINT32_MAX;
    size_t bytes, width = p->wide ? 8 : 4;
    if (!r && p->anchors &&
        (ckd_mul(&bytes, p->anchors, width) ||
         (r = build_allocate(&b, bytes, &p->anchor_contents))))
        r = r ? r : -EOVERFLOW;
    if (!r && p->providers &&
        (ckd_mul(&bytes, p->providers, sizeof(*p->provider_meta)) ||
         (r = build_allocate(&b, bytes, (void **)&p->provider_meta))))
        r = r ? r : -EOVERFLOW;
    if (!r &&
        (ckd_mul(&bytes, p->input.count, width) || (r = build_allocate(&b, bytes, &p->node_data))))
        r = r ? r : -EOVERFLOW;
    if (!r && (ckd_mul(&bytes, p->contents, width) ||
               (r = build_allocate(&b, bytes, &p->content_profiles))))
        r = r ? r : -EOVERFLOW;
    if (!r &&
        (ckd_mul(&bytes, p->images, width) || (r = build_allocate(&b, bytes, &p->image_contents))))
        r = r ? r : -EOVERFLOW;
    if (!r && (ckd_mul(&bytes, p->box_count, sizeof(*p->boxes)) ||
               (r = build_allocate(&b, bytes, (void **)&p->boxes))))
        r = r ? r : -EOVERFLOW;
    for (uint64_t i = 0; !r && i < p->box_count; ++i)
        p->boxes[i] = &gb_style_sheet_box_at(sheet, i)->style;
    uint64_t view_count = gb_view_topology_count(topology);
    if (!r && view_count) {
        uint64_t min_cap;
        if (ckd_mul(&min_cap, view_count, 2) || min_cap > (UINT64_C(1) << 62))
            r = -EOVERFLOW;
        else {
            if (min_cap < 4)
                min_cap = 4;
            uint64_t id_cap = stdc_bit_ceil(min_cap);
            bool id_wide = view_count >= UINT32_MAX;
            size_t id_width = id_wide ? sizeof(uint64_t) : sizeof(uint32_t);
            if (id_cap > SIZE_MAX || ckd_mul(&bytes, (size_t)id_cap, id_width) ||
                (r = build_allocate(&b, bytes, &p->id_table)))
                r = r ? r : -EOVERFLOW;
            else {
                memset(p->id_table, 0, bytes);
                p->id_mask = id_cap - 1;
                p->id_wide = id_wide;
                for (uint64_t i = 0; i < view_count; ++i) {
                    uint64_t id = p->nodes[i].identity;
                    if (!id)
                        continue;
                    uint64_t slot = identity_hash(id) & p->id_mask;
                    for (;;) {
                        uint64_t cur = index_at(p->id_table, slot, p->id_wide);
                        if (!cur) {
                            index_put(p->id_table, slot, p->id_wide, i + 1);
                            break;
                        }
                        if (p->nodes[cur - 1].identity == id)
                            break;
                        slot = (slot + 1) & p->id_mask;
                    }
                }
            }
        }
    }
    uint64_t last_follower_view = 0;
    for (uint64_t i = 0; !r && i < p->input.count; ++i) {
        struct gb_box_node bnode;
        r = gb_box_tree_node(tree, i, &bnode);
        if (r)
            break;
        uint64_t bprof = index_at(p->input.profiles, i, p->input.wide);
        if (bnode.kind == GB_VIEW_SCROLL ||
            (bprof < p->box_count && p->boxes[bprof]->overflow == GB_BOX_SCROLL)) {
            ++p->scrollables;
            p->interactive = true;
        }
        if (bprof < p->box_count && (p->boxes[bprof]->flags & GB_BOX_FOLLOWER)) {
            if (ckd_add(&p->follower_count, p->follower_count, 1u)) {
                r = -EOVERFLOW;
                break;
            }
            last_follower_view = bnode.view;
            p->interactive = true;
        }
    }
    if (!r && p->scrollables) {
        size_t pwidth = p->input.wide ? 8 : 4, pbytes;
        uint64_t total_boxes;
        if (ckd_add(&total_boxes, p->box_count, p->scrollables) ||
            (!p->input.wide && total_boxes > UINT32_MAX) ||
            ckd_mul(&bytes, p->scrollables, sizeof(*p->scroll_nodes)) ||
            (r = build_allocate(&b, bytes, (void **)&p->scroll_nodes)) ||
            ckd_mul(&bytes, p->scrollables, sizeof(*p->scroll_views)) ||
            (r = build_allocate(&b, bytes, (void **)&p->scroll_views)) ||
            ckd_mul(&pbytes, p->input.count, pwidth) ||
            (r = build_allocate(&b, pbytes, &p->scroll_profiles)))
            r = r ? r : -EOVERFLOW;
        else {
            memcpy(p->scroll_profiles, p->input.profiles, pbytes);
            uint64_t sc = 0;
            for (uint64_t i = 0; i < p->input.count; ++i) {
                struct gb_box_node bnode;
                (void)gb_box_tree_node(tree, i, &bnode);
                uint64_t bprof = index_at(p->input.profiles, i, p->input.wide);
                const struct gb_box_style *st = box_at(p, bprof);
                if (bnode.kind == GB_VIEW_SCROLL || (st && st->overflow == GB_BOX_SCROLL)) {
                    p->scroll_nodes[sc] = i;
                    p->scroll_views[sc] = bnode.view;
                    index_put(p->scroll_profiles, i, p->input.wide, p->box_count + sc);
                    ++sc;
                }
            }
        }
    }
    uint64_t text = 0, image = 0, anchor = 0, pslot = 0;
    for (uint64_t i = 0; !r && i < p->input.count; ++i) {
        struct gb_box_node node;
        r = gb_box_tree_node(tree, i, &node);
        if (r)
            break;
        item = find(&b, gb_style_sheet_context(sheet, node.view));
        if (profile_has_semantic(&item->value))
            ++p->semantic_count;
        if (item->value.state_flags)
            ++p->stateful_count;
        if (item->value.state_flags & (STATE_HAS_HOVER | STATE_HAS_ACTIVE)) {
            p->has_pointer_states = true;
            p->interactive = true;
        }
        const struct gb_decl_node *definition =
            gb_declarations_node(declarations, gb_view_node_definition(&p->nodes[node.view]));
        if (node.kind != GB_VIEW_ROW && node.kind != GB_VIEW_COLUMN && node.kind != GB_VIEW_GRID &&
            node.kind != GB_VIEW_OVERLAY && node.kind != GB_VIEW_SCROLL &&
            node.kind != GB_VIEW_TRIBAND && node.kind != GB_VIEW_FITS &&
            node.kind != GB_VIEW_TEXT && node.kind != GB_VIEW_IMAGE &&
            node.kind != GB_VIEW_PROVIDER) {
            r = fail(error, -ENOTSUP, definition->source, GB_SCHEMA_NONE);
            break;
        }
        if (node.kind == GB_VIEW_TRIBAND && node.children > 3) {
            r = fail(error, -EINVAL, definition->source, GB_SCHEMA_NONE);
            break;
        }
        if (node.kind == GB_VIEW_TEXT || node.kind == GB_VIEW_IMAGE) {
            if (definition->flags & (GB_NODE_IME_END | GB_NODE_IME_CELL))
                index_put(p->anchor_contents, anchor++, p->wide, text);
            if (text >= p->contents || p->content_views[text] != node.view) {
                r = -EPROTO;
                break;
            }
            if (node.kind == GB_VIEW_IMAGE) {
                if (image >= p->images) {
                    r = -EPROTO;
                    break;
                }
                index_put(p->node_data, i, p->wide, image);
                index_put(p->image_contents, image++, p->wide, text);
            } else
                index_put(p->node_data, i, p->wide, text);
            index_put(p->content_profiles, text++, p->wide, item->slot);
            struct gb_decl_content_program code;
            r = gb_declarations_content_program(
                declarations, gb_view_node_definition(&p->nodes[node.view]), &code);
            if (r == -ENODATA)
                r = 0;
            else if (!r && node.kind == GB_VIEW_TEXT) {
                if (code.program.source_count > p->max_sources)
                    p->max_sources = code.program.source_count;
                if (code.program.cell_count > p->max_cells)
                    p->max_cells = code.program.cell_count;
            }
        } else if (node.kind == GB_VIEW_PROVIDER) {
            if (pslot >= p->providers) {
                r = -EPROTO;
                break;
            }
            struct provider_meta *meta = &p->provider_meta[pslot];
            resolve_provider_meta(p, declarations, node.view, meta);
            meta->view = node.view;
            meta->profile = item->slot;
            if (!meta->options.has_row_id) {
                uint32_t source;
                meta->options.has_row_id =
                    !gb_view_snapshot_row(snapshot, node.view, &source, &meta->options.row_id);
            }
            index_put(p->node_data, i, p->wide, pslot++);
        } else
            index_put(p->node_data, i, p->wide, item->slot);
    }
    if (!r && (text != p->contents || image != p->images || anchor != p->anchors ||
               pslot != p->providers))
        r = -EPROTO;
    for (unsigned block = 0; !r && block < 64 && b.blocks[block]; ++block) {
        uint64_t capacity = UINT64_C(1) << block, first = capacity - 1;
        uint64_t used = b.count - first < capacity ? b.count - first : capacity;
        for (uint64_t i = 0; i < used; ++i) {
            if (b.blocks[block][i].value.state_flags) {
                if (p->variant_count == UINT32_MAX) {
                    r = -EOVERFLOW;
                    break;
                }
                b.blocks[block][i].value.variant_index = (uint32_t)p->variant_count++;
            }
        }
    }
    if (!r && p->variant_count &&
        (ckd_mul(&bytes, p->variant_count, sizeof(*p->variants)) ||
         (r = build_allocate(&b, bytes, (void **)&p->variants))))
        r = r ? r : -EOVERFLOW;
    for (unsigned block = 0; !r && block < 64 && b.blocks[block]; ++block) {
        uint64_t capacity = UINT64_C(1) << block, first = capacity - 1;
        uint64_t used = b.count - first < capacity ? b.count - first : capacity;
        size_t old_bytes = (size_t)capacity * sizeof(struct style_item);
        for (uint64_t i = 0; i < used; ++i) {
            struct profile value = b.blocks[block][i].value;
            if (value.variant_index != UINT32_MAX)
                p->variants[value.variant_index] = b.blocks[block][i].variants;
            memcpy((uint8_t *)b.blocks[block] + i * sizeof(value), &value, sizeof(value));
        }
        size_t next_bytes = (size_t)used * sizeof(struct profile);
        void *small = realloc(b.blocks[block], next_bytes);
        if (!small)
            r = -ENOMEM;
        else {
            b.blocks[block] = small;
            b.used -= old_bytes - next_bytes;
        }
    }
    if (!r && (ckd_mul(&bytes, p->profile_count, sizeof(*p->profiles)) ||
               (r = build_allocate(&b, bytes, (void **)&p->profiles))))
        r = r ? r : -EOVERFLOW;
    for (unsigned block = 0; !r && block < 64 && b.blocks[block]; ++block) {
        uint64_t capacity = UINT64_C(1) << block, first = capacity - 1;
        uint64_t used = b.count - first < capacity ? b.count - first : capacity;
        size_t copied = (size_t)used * sizeof(*p->profiles);
        memcpy(p->profiles + first, b.blocks[block], copied);
        free(b.blocks[block]);
        b.blocks[block] = nullptr;
        b.used -= copied;
    }
    for (unsigned i = 0; i < 64; ++i)
        free(b.blocks[i]);
    if (!r && p->providers > 1) {
        uint64_t *slots;
        size_t slot_bytes = (size_t)p->providers * sizeof(*slots);
        r = build_allocate(&b, slot_bytes, (void **)&slots);
        if (!r) {
            for (uint64_t i = 0; i < p->providers; ++i)
                slots[i] = i;
            qsort_r(slots, (size_t)p->providers, sizeof(*slots), projection_index_order,
                    p->provider_meta);
            uint64_t first = slots[0];
            for (uint64_t i = 0; i < p->providers; ++i) {
                uint64_t k = slots[i];
                if (projection_order(&p->provider_meta[first], &p->provider_meta[k]))
                    first = k;
                p->provider_meta[k].projection = first;
            }
            free(slots);
            b.used -= slot_bytes;
        }
    }
    if (!r && p->stateful_count) {
        size_t swidth = p->input.wide ? sizeof(uint64_t) : sizeof(uint32_t);
        if (ckd_mul(&bytes, p->stateful_count, swidth) ||
            (r = build_allocate(&b, bytes, &p->stateful_boxes)))
            r = r ? r : -EOVERFLOW;
    }
    if (!r && p->follower_count) {
        size_t row_bytes;
        size_t row_width =
            p->input.wide ? sizeof(struct follower_meta) : sizeof(struct narrow_follower);
        if (ckd_mul(&row_bytes, p->follower_count, row_width)) {
            r = -EOVERFLOW;
        } else {
            uint64_t groups = (last_follower_view >> 6) + 1;
            size_t group_bytes, total;
            /* Never spend more on lookup than the compact rows saved. The
             * index is optional and only consumes capacity left after all
             * required storage has been allocated. */
            if (!p->input.wide && p->follower_count > 1 && groups <= UINT32_MAX &&
                !ckd_mul(&group_bytes, groups, sizeof(struct follower_group)) &&
                group_bytes / (sizeof(struct follower_meta) - sizeof(struct narrow_follower)) <
                    p->follower_count &&
                !ckd_add(&total, row_bytes, group_bytes) &&
                !build_allocate(&b, total, &p->followers)) {
                p->follower_groups = (uint32_t)groups;
                memset(follower_groups(p), 0, group_bytes);
            } else
                r = build_allocate(&b, row_bytes, &p->followers);
        }
    }
    if (!r && (p->follower_count || p->stateful_count)) {
        uint32_t fi = 0;
        uint64_t si = 0;
        for (uint64_t i = 0; i < p->input.count; ++i) {
            if (p->stateful_count) {
                const struct profile *prof = &p->profiles[box_profile_index(p, i)];
                if (prof->state_flags && prof->variant_index < p->variant_count)
                    index_put(p->stateful_boxes, si++, p->input.wide, i);
            }
            if (!p->follower_count)
                continue;
            uint64_t bprof = index_at(p->input.profiles, i, p->input.wide);
            if (bprof >= p->box_count || !(p->boxes[bprof]->flags & GB_BOX_FOLLOWER))
                continue;
            uint64_t view = index_at(p->input.sources, i, p->input.wide);
            uint64_t parent = i ? i - index_at(p->input.parents, i, p->input.wide) : UINT64_MAX;
            uint32_t tau = follower_tau_usec(p->boxes[bprof]->follower_tau);
            if (p->input.wide)
                ((struct follower_meta *)p->followers)[fi] =
                    (struct follower_meta){i, parent, view, tau, 0};
            else {
                ((struct narrow_follower *)p->followers)[fi] =
                    (struct narrow_follower){(uint32_t)i, tau};
                if (p->follower_groups) {
                    struct follower_group *group = &follower_groups(p)[view >> 6];
                    uint64_t bits;
                    memcpy(&bits, group->bits, sizeof(bits));
                    if (!bits)
                        group->first = fi;
                    bits |= UINT64_C(1) << (view & 63);
                    memcpy(group->bits, &bits, sizeof(bits));
                }
            }
            ++fi;
        }
        p->stateful_count = si;
    }
    if (r) {
        gb_presentation_program_release(p);
        if (!error || !error->error)
            fail(error, r, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        return r;
    }
    p->input.owner = p;
    p->input.style = box_at;
    p->input.acquire = program_acquire;
    p->input.release = program_release;
    p->allocation = b.used;
    *out = p;
    return 0;
}
void gb_presentation_program_acquire(struct gb_presentation_program *p)
{
    if (p && p->references++ == SIZE_MAX)
        abort();
}
void gb_presentation_program_release(struct gb_presentation_program *p)
{
    if (!p || --p->references)
        return;
    free(p->profiles);
    free(p->variants);
    free(p->boxes);
    free(p->id_table);
    free(p->node_data);
    free(p->content_profiles);
    free(p->image_contents);
    free(p->anchor_contents);
    free(p->stateful_boxes);
    free(p->provider_meta);
    free(p->scroll_nodes);
    free(p->scroll_views);
    free(p->scroll_profiles);
    free(p->followers);
    gb_box_tree_release(p->tree);
    gb_view_program_release(p->view);
    free(p);
}
size_t gb_presentation_program_allocation(const struct gb_presentation_program *p)
{
    return p ? p->allocation : 0;
}

struct memory {
    size_t references, used, limit;
};
struct provider_blob {
    size_t references;
    uint32_t length;
    float span_width, span_height;
    uint8_t data[];
};
struct content_block {
    size_t references;
    void *values[];
};
struct gb_presentation_snapshot {
    struct memory *memory;
    struct gb_presentation_program *program;
    struct gb_view_snapshot *input;
    struct provider_blob **providers;
    struct scroll_box *scroll_boxes;
    uint64_t *follower_targets;
    uint64_t revision, hovered_view, active_view;
    struct gb_text_anchor anchor;
    uint64_t edit_node;
    size_t references, initialized;
    struct content_block *blocks[];
};
enum phase { IDLE, MARK, EVALUATE, COPY_DIRECTORY, STORE_VALUE, ANCHOR };
struct caret_value {
    uint64_t value, prior, undo;
};
enum provider_binding : uint8_t {
    PROVIDER_SNAPSHOT,
    PROVIDER_STAGED,
    PROVIDER_EXTERNAL,
    PROVIDER_INVALID,
    PROVIDER_RETRY
};
struct gb_presentation_state {
    struct memory *memory;
    struct gb_presentation_program *program;
    struct gb_epoch_allocator *epochs;
    struct gb_binding *executor;
    struct gb_binding_source *sources;
    struct gb_view_snapshot *input, *pending_input;
    struct gb_presentation_snapshot *current, *candidate;
    struct provider_blob **providers, **staged_providers;
    enum provider_binding *provider_binding;
    struct gb_pixel_asset **static_images;
    struct scroll_override *scrolls;
    uint64_t *follower_targets;
    void *pending_value;
    uint64_t *queue;
    uint8_t *marked;
    size_t queue_count, queue_capacity, at, executor_bytes;
    uint64_t initial_at, consumer_at;
    uint32_t source_at;
    uint64_t anchor_at;
    struct caret_value *caret_values;
    uint64_t undo;
    uint64_t edit_node, hovered_id, active_id, hovered_view, active_view;
    struct gb_text_anchor anchor;
    bool anchor_dirty;
    enum phase phase;
    bool evaluating, visual_changed, external_dirty, provider_checked;
    struct gb_style_error error;
};
static size_t directories(const struct gb_presentation_program *p)
{
    return (size_t)(p->contents / CHUNK + (p->contents % CHUNK != 0));
}
struct edit_route {
    uint64_t owner;
    uint32_t action, slot;
};
static size_t block_count(const struct gb_presentation_program *p, size_t block)
{
    uint64_t remaining = p->contents - (uint64_t)block * CHUNK;
    return remaining < CHUNK ? (size_t)remaining : CHUNK;
}
static void memory_acquire(struct memory *m)
{
    if (m->references++ == SIZE_MAX)
        abort();
}
static void memory_release(struct memory *m)
{
    if (!--m->references) {
        if (m->used != sizeof(*m))
            abort();
        free(m);
    }
}
static int allocate(struct memory *m, size_t bytes, void **out)
{
    *out = nullptr;
    if (bytes > m->limit - m->used)
        return -ENOSPC;
    if (!bytes)
        return 0;
    void *p = calloc(1, bytes);
    if (!p)
        return -ENOMEM;
    m->used += bytes;
    *out = p;
    return 0;
}
static void *allocate_ptr(struct memory *m, size_t bytes, int *error)
{
    void *p = nullptr;
    *error = allocate(m, bytes, &p);
    return p;
}
static void release(struct memory *m, void *data, size_t bytes)
{
    if (data) {
        m->used -= bytes;
        free(data);
    }
}
static void blob_acquire(struct provider_blob *blob)
{
    if (blob && blob->references++ == SIZE_MAX)
        abort();
}
static void blob_release(struct memory *m, struct provider_blob *blob)
{
    if (!blob || --blob->references)
        return;
    release(m, blob, sizeof(*blob) + blob->length);
}
struct subtree_output {
    struct memory *memory;
    struct provider_blob *blob;
    uint8_t *data;
    uint32_t length;
};
static int subtree_allocate(struct subtree_output *out, uint32_t length)
{
    if (!length)
        return -EINVAL;
    if (out->memory) {
        size_t bytes;
        if (ckd_add(&bytes, sizeof(*out->blob), length))
            return -EOVERFLOW;
        int r = 0;
        out->blob = allocate_ptr(out->memory, bytes, &r);
        if (r || !out->blob)
            return r ? r : -ENOMEM;
        out->blob->references = 1;
        out->blob->length = length;
        out->blob->span_width = out->blob->span_height = 0;
        out->data = out->blob->data;
    } else {
        out->data = malloc(length);
        if (!out->data)
            return -ENOMEM;
    }
    out->length = length;
    return 0;
}
static int build_model_subtree(const struct gb_model *model,
                               const struct gb_provider_model_options *options,
                               struct subtree_output *out);
static void block_acquire(struct content_block *block)
{
    if (block && block->references++ == SIZE_MAX)
        abort();
}
static bool image_content(const struct gb_presentation_program *p, uint64_t content)
{
    return gb_view_node_kind(&p->nodes[p->content_views[content]]) == GB_VIEW_IMAGE;
}
static void value_acquire(const struct gb_presentation_program *p, uint64_t index, void *value)
{
    if (!value)
        return;
    if (image_content(p, index))
        gb_pixel_asset_acquire(value);
    else
        gb_text_snapshot_acquire(value);
}
static void value_release(const struct gb_presentation_program *p, uint64_t index, void *value)
{
    if (image_content(p, index))
        gb_pixel_asset_release(value);
    else
        gb_text_snapshot_release(value);
}
static void block_release(struct memory *m, const struct gb_presentation_program *p,
                          struct content_block *block, size_t index)
{
    if (!block || --block->references)
        return;
    size_t count = block_count(p, index);
    for (size_t i = 0; i < count; ++i)
        value_release(p, (uint64_t)index * CHUNK + i, block->values[i]);
    release(m, block, sizeof(*block) + count * sizeof(*block->values));
}
void gb_presentation_snapshot_acquire(struct gb_presentation_snapshot *snapshot)
{
    if (snapshot && snapshot->references++ == SIZE_MAX)
        abort();
}
void gb_presentation_snapshot_release(struct gb_presentation_snapshot *snapshot)
{
    if (!snapshot || --snapshot->references)
        return;
    struct memory *m = snapshot->memory;
    struct gb_presentation_program *p = snapshot->program;
    for (size_t i = 0; i < snapshot->initialized; ++i)
        block_release(m, p, snapshot->blocks[i], i);
    if (snapshot->providers) {
        for (uint64_t i = 0; i < p->providers; ++i)
            blob_release(m, snapshot->providers[i]);
        release(m, snapshot->providers, (size_t)p->providers * sizeof(*snapshot->providers));
    }
    if (snapshot->scroll_boxes)
        release(m, snapshot->scroll_boxes,
                (size_t)p->scrollables * sizeof(*snapshot->scroll_boxes));
    if (snapshot->follower_targets)
        release(m, snapshot->follower_targets,
                (size_t)p->follower_count * sizeof(*snapshot->follower_targets));
    gb_view_snapshot_release(snapshot->input);
    release(m, snapshot,
            sizeof(*snapshot) + directories(p) * sizeof(*snapshot->blocks) +
                (p->text_actions ? sizeof(struct edit_route) : 0));
    gb_presentation_program_release(p);
    memory_release(m);
}
static void *value_at(const struct gb_presentation_snapshot *snapshot, uint64_t text)
{
    if (!snapshot || text >= snapshot->program->contents)
        return nullptr;
    struct content_block *block = snapshot->blocks[text / CHUNK];
    return block ? block->values[text % CHUNK] : nullptr;
}
static uint64_t find_view_by_identity(const struct gb_presentation_program *p, uint64_t identity)
{
    if (!p || !identity || !p->id_table)
        return UINT64_MAX;
    uint64_t slot = identity_hash(identity) & p->id_mask;
    for (;;) {
        uint64_t entry = index_at(p->id_table, slot, p->id_wide);
        if (!entry)
            return UINT64_MAX;
        uint64_t idx = entry - 1;
        if (p->nodes[idx].identity == identity)
            return idx;
        slot = (slot + 1) & p->id_mask;
    }
}
static bool view_contains(const struct gb_presentation_program *p, uint64_t ancestor,
                          uint64_t target)
{
    if (ancestor == UINT64_MAX || target == UINT64_MAX || target < ancestor)
        return false;
    return target - ancestor < gb_view_node_size(&p->nodes[ancestor]);
}
static uint64_t view_walk_up(const struct gb_presentation_program *p, uint64_t view, uint8_t hops)
{
    uint64_t cur = view;
    for (uint8_t i = 0; i < hops; ++i) {
        do {
            if (!p->nodes[cur].parent_distance)
                return UINT64_MAX;
            cur -= p->nodes[cur].parent_distance;
        } while (gb_view_node_kind(&p->nodes[cur]) == GB_VIEW_REFERENCE);
    }
    return cur;
}
static uint64_t follower_active_sibling(const struct gb_presentation_program *p, uint64_t f,
                                        uint64_t active_view)
{
    if (active_view == UINT64_MAX || f >= p->follower_count)
        return UINT64_MAX;
    const struct follower_meta fm = follower_at(p, f);
    if (fm.parent_box == UINT64_MAX)
        return UINT64_MAX;
    uint64_t parent_view = index_at(p->input.sources, fm.parent_box, p->input.wide);
    if (!view_contains(p, parent_view, active_view))
        return UINT64_MAX;
    uint64_t box = gb_box_tree_owner(p->tree, active_view);
    while (box != UINT64_MAX && box != fm.parent_box) {
        struct gb_box_node bnode;
        if (gb_box_tree_node(p->tree, box, &bnode))
            return UINT64_MAX;
        if (bnode.parent == fm.parent_box) {
            if (box == fm.box_node)
                return UINT64_MAX;
            uint64_t bprof = index_at(p->input.profiles, box, p->input.wide);
            const struct gb_box_style *st = box_at(p, bprof);
            if (st && (st->flags & GB_BOX_FOLLOWER))
                return UINT64_MAX;
            return bnode.view;
        }
        box = bnode.parent;
    }
    return UINT64_MAX;
}
static uint64_t resolve_follower_target(const struct gb_presentation_snapshot *snapshot, uint64_t f)
{
    if (!snapshot || f >= snapshot->program->follower_count)
        return UINT64_MAX;
    if (snapshot->follower_targets && snapshot->follower_targets[f] != UINT64_MAX)
        return snapshot->follower_targets[f];
    return follower_active_sibling(snapshot->program, f, snapshot->active_view);
}
static unsigned box_effective_state(const struct gb_presentation_program *p, uint64_t box_node,
                                    uint64_t h_view, uint64_t a_view)
{
    if (box_node >= p->input.count)
        return 0;
    const struct profile *prof = &p->profiles[box_profile_index(p, box_node)];
    if (!(prof->state_flags & (STATE_HAS_HOVER | STATE_HAS_ACTIVE)))
        return 0;
    uint64_t owner_view = index_at(p->input.sources, box_node, p->input.wide);
    unsigned bits = 0;
    if ((prof->state_flags & STATE_HAS_HOVER) && view_contains(p, owner_view, h_view))
        bits |= 1u;
    if ((prof->state_flags & STATE_HAS_ACTIVE) && view_contains(p, owner_view, a_view))
        bits |= 2u;
    return bits;
}
static bool chain_changed(const struct gb_presentation_program *p, uint64_t start_view,
                          uint64_t old_h, uint64_t old_a, uint64_t new_h, uint64_t new_a)
{
    if (start_view == UINT64_MAX)
        return false;
    for (uint64_t cur = start_view;;) {
        uint64_t box_node = gb_box_tree_owner(p->tree, cur);
        if (box_effective_state(p, box_node, old_h, old_a) !=
            box_effective_state(p, box_node, new_h, new_a))
            return true;
        if (!p->nodes[cur].parent_distance)
            return false;
        cur -= p->nodes[cur].parent_distance;
    }
}
static int candidate(struct gb_presentation_state *s)
{
    size_t bytes, pbytes = 0, scbytes = 0, fbytes = 0;
    if (ckd_mul(&bytes, directories(s->program), sizeof(struct content_block *)) ||
        ckd_add(&bytes, bytes, sizeof(struct gb_presentation_snapshot)) ||
        (s->program->text_actions && ckd_add(&bytes, bytes, sizeof(struct edit_route))) ||
        ckd_mul(&pbytes, s->program->providers, sizeof(struct provider_blob *)) ||
        ckd_mul(&scbytes, s->program->scrollables, sizeof(struct scroll_box)) ||
        ckd_mul(&fbytes, s->program->follower_count, sizeof(uint64_t)))
        return -EOVERFLOW;
    size_t avail = s->memory->limit - s->memory->used;
    if (pbytes > avail || scbytes > avail - pbytes || fbytes > avail - pbytes - scbytes ||
        bytes > avail - pbytes - scbytes - fbytes)
        return -ENOSPC;
    int r = allocate(s->memory, bytes, (void **)&s->candidate);
    if (r)
        return r;
    *s->candidate = (struct gb_presentation_snapshot){
        .memory = s->memory,
        .program = s->program,
        .references = 1,
        .hovered_view = s->program->has_pointer_states
                            ? find_view_by_identity(s->program, s->hovered_id)
                            : UINT64_MAX,
        .active_view = (s->program->has_pointer_states || s->program->follower_count)
                           ? find_view_by_identity(s->program, s->active_id)
                           : UINT64_MAX};
    memory_acquire(s->memory);
    gb_presentation_program_acquire(s->program);
    if (pbytes) {
        r = allocate(s->memory, pbytes, (void **)&s->candidate->providers);
        if (r) {
            gb_presentation_snapshot_release(s->candidate);
            s->candidate = nullptr;
            return r;
        }
        for (uint64_t i = 0; i < s->program->providers; ++i) {
            struct provider_blob *pb =
                (s->provider_binding && s->provider_binding[i] == PROVIDER_STAGED)
                    ? s->staged_providers[i]
                    : s->providers[i];
            s->candidate->providers[i] = pb;
            blob_acquire(pb);
        }
    }
    if (scbytes) {
        r = allocate(s->memory, scbytes, (void **)&s->candidate->scroll_boxes);
        if (r) {
            gb_presentation_snapshot_release(s->candidate);
            s->candidate = nullptr;
            return r;
        }
        const struct gb_presentation_program *p = s->program;
        for (uint64_t i = 0; i < p->scrollables; ++i) {
            uint64_t bprof = index_at(p->input.profiles, p->scroll_nodes[i], p->input.wide);
            const struct gb_box_style *base = box_at(p, bprof);
            struct scroll_box sb = {.style = *base, .ext = *gb_box_style_ext(base)};
            sb.style.ext_tag = GB_BOX_EXT_MAGIC;
            sb.ext.scroll[0] = s->scrolls[i].x;
            sb.ext.scroll[1] = s->scrolls[i].y;
            s->candidate->scroll_boxes[i] = sb;
        }
    }
    if (fbytes) {
        r = allocate(s->memory, fbytes, (void **)&s->candidate->follower_targets);
        if (r) {
            gb_presentation_snapshot_release(s->candidate);
            s->candidate = nullptr;
            return r;
        }
        memcpy(s->candidate->follower_targets, s->follower_targets, fbytes);
    }
    if (s->program->interactive) {
        s->candidate->input = s->pending_input;
        gb_view_snapshot_acquire(s->candidate->input);
    }
    return 0;
}
static int store_cell_in(struct memory *m, const struct gb_presentation_program *p,
                         struct gb_presentation_snapshot *snap, uint64_t text, void *val)
{
    size_t index = (size_t)(text / CHUNK), count = block_count(p, index);
    struct content_block *block = snap->blocks[index];
    if (!block || block->references > 1) {
        struct content_block *copy;
        int r = allocate(m, sizeof(*copy) + count * sizeof(*copy->values), (void **)&copy);
        if (r)
            return r;
        copy->references = 1;
        if (block)
            for (size_t i = 0; i < count; ++i) {
                copy->values[i] = block->values[i];
                value_acquire(p, (uint64_t)index * CHUNK + i, copy->values[i]);
            }
        block_release(m, p, block, index);
        snap->blocks[index] = block = copy;
    }
    value_release(p, text, block->values[text % CHUNK]);
    block->values[text % CHUNK] = val;
    return 0;
}
static int store_value(struct gb_presentation_state *s)
{
    uint64_t text = s->queue[s->at];
    int r = store_cell_in(s->memory, s->program, s->candidate, text, s->pending_value);
    if (r)
        return r;
    s->pending_value = nullptr;
    s->visual_changed = true;
    return 0;
}
static int enqueue(struct gb_presentation_state *s, uint64_t text)
{
    if (text >= s->program->contents)
        return -EPROTO;
    uint8_t mask = (uint8_t)(1u << (text % 8));
    if (s->marked[text / 8] & mask)
        return 0;
    if (s->queue_count == s->queue_capacity) {
        size_t wanted, bytes;
        if (ckd_add(&wanted, s->queue_count, 1) || ckd_mul(&bytes, wanted, sizeof(*s->queue)))
            return -EOVERFLOW;
        size_t old = s->queue_capacity * sizeof(*s->queue);
        if (bytes - old > s->memory->limit - s->memory->used)
            return -ENOSPC;
        size_t capacity =
            s->queue_capacity && s->queue_capacity <= SIZE_MAX / 2 ? s->queue_capacity * 2 : wanted;
        size_t maximum = (s->memory->limit - s->memory->used + old) / sizeof(*s->queue);
        if (capacity > maximum)
            capacity = maximum;
        if (capacity < wanted)
            capacity = wanted;
        bytes = capacity * sizeof(*s->queue);
        void *grown = realloc(s->queue, bytes);
        if (!grown)
            return -ENOMEM;
        s->queue = grown;
        s->queue_capacity = capacity;
        s->memory->used += bytes - old;
    }
    s->queue[s->queue_count++] = text;
    if (s->program->anchors) {
        uint64_t v = s->program->content_views[text];
        const struct gb_decl_node *n =
            gb_declarations_node(gb_view_program_declarations(s->program->view),
                                 gb_view_node_definition(&s->program->nodes[v]));
        if (n->flags & (GB_NODE_IME_END | GB_NODE_IME_CELL))
            s->anchor_dirty = true;
    }
    s->marked[text / 8] |= mask;
    return 0;
}
static void clear_work(struct gb_presentation_state *s)
{
    for (size_t i = 0; i < s->queue_count; ++i) {
        uint64_t text = s->queue[i];
        s->marked[text / 8] &= (uint8_t)~(1u << (text % 8));
    }
    s->queue_count = s->at = 0;
    s->evaluating = false;
    gb_binding_executor_cancel(s->executor);
}
static void clear_staged_providers(struct gb_presentation_state *s)
{
    if (!s->staged_providers || !s->provider_binding)
        return;
    for (uint64_t i = 0; i < s->program->providers; ++i) {
        if (s->provider_binding[i] == PROVIDER_STAGED) {
            blob_release(s->memory, s->staged_providers[i]);
            s->staged_providers[i] = nullptr;
            s->provider_binding[i] = PROVIDER_SNAPSHOT;
        }
    }
}
void gb_presentation_cancel(struct gb_presentation_state *s)
{
    if (!s || s->phase == IDLE)
        return;
    while (s->undo) {
        struct caret_value *c = &s->caret_values[s->undo - 1];
        c->value = c->prior;
        s->undo = c->undo;
    }
    if (s->pending_value)
        value_release(s->program, s->queue[s->at], s->pending_value);
    s->pending_value = nullptr;
    clear_work(s);
    gb_presentation_snapshot_release(s->candidate);
    s->candidate = nullptr;
    clear_staged_providers(s);
    gb_view_snapshot_release(s->pending_input);
    s->pending_input = nullptr;
    s->phase = IDLE;
}
int gb_presentation_state_create(struct gb_presentation_state **out,
                                 struct gb_presentation_program *p,
                                 struct gb_epoch_allocator *epochs,
                                 struct gb_text_budget *text_budget, uint32_t output_bytes,
                                 size_t budget)
{
    if (!out || !p || !epochs || !text_budget || !output_bytes)
        return -EINVAL;
    size_t source_bytes, marks = (size_t)(p->contents / 8 + (p->contents % 8 != 0)), executor_bytes,
                         prov_bytes, prov_flag_bytes = (size_t)p->providers, simg_bytes,
                         scroll_bytes, follower_bytes, minimum;
    int r = gb_binding_executor_size(p->max_sources, p->max_cells, &executor_bytes);
    if (r || ckd_mul(&source_bytes, p->max_sources, sizeof(struct gb_binding_source)) ||
        ckd_mul(&prov_bytes, p->providers, sizeof(struct provider_blob *)) ||
        ckd_mul(&simg_bytes, p->images, sizeof(struct gb_pixel_asset *)) ||
        ckd_mul(&scroll_bytes, p->scrollables, sizeof(struct scroll_override)) ||
        ckd_mul(&follower_bytes, p->follower_count, sizeof(uint64_t)) ||
        ckd_add(&minimum, sizeof(struct memory), sizeof(struct gb_presentation_state)) ||
        ckd_add(&minimum, minimum, marks) || ckd_add(&minimum, minimum, source_bytes) ||
        ckd_add(&minimum, minimum, prov_bytes) || ckd_add(&minimum, minimum, prov_bytes) ||
        ckd_add(&minimum, minimum, prov_flag_bytes) || ckd_add(&minimum, minimum, simg_bytes) ||
        ckd_add(&minimum, minimum, scroll_bytes) || ckd_add(&minimum, minimum, follower_bytes) ||
        ckd_add(&minimum, minimum, executor_bytes))
        return r ? r : -EOVERFLOW;
    if (minimum > budget)
        return -ENOSPC;
    struct memory *m = malloc(sizeof(*m));
    if (!m)
        return -ENOMEM;
    *m = (struct memory){1, sizeof(*m), budget};
    struct gb_presentation_state *s = nullptr;
    r = allocate(m, sizeof(*s), (void **)&s);
    if (r) {
        memory_release(m);
        return r;
    }
    s->memory = m;
    s->program = p;
    s->epochs = epochs;
    s->hovered_view = UINT64_MAX;
    s->active_view = UINT64_MAX;
    gb_presentation_program_acquire(p);
    size_t caret_bytes;
    if (ckd_mul(&caret_bytes, p->anchors, sizeof(*s->caret_values)))
        r = -EOVERFLOW;
    else if (caret_bytes)
        r = allocate(m, caret_bytes, (void **)&s->caret_values);
    if (!r && prov_bytes)
        r = allocate(m, prov_bytes, (void **)&s->providers);
    if (!r && prov_bytes)
        r = allocate(m, prov_bytes, (void **)&s->staged_providers);
    if (!r && prov_flag_bytes)
        r = allocate(m, prov_flag_bytes, (void **)&s->provider_binding);
    if (!r && simg_bytes)
        r = allocate(m, simg_bytes, (void **)&s->static_images);
    if (!r && scroll_bytes) {
        r = allocate(m, scroll_bytes, (void **)&s->scrolls);
        if (!r) {
            for (uint64_t i = 0; i < p->scrollables; ++i) {
                uint64_t bprof = index_at(p->input.profiles, p->scroll_nodes[i], p->input.wide);
                const struct gb_box_ext *ext = gb_box_style_ext(box_at(p, bprof));
                s->scrolls[i] = (struct scroll_override){ext->scroll[0], ext->scroll[1]};
            }
        }
    }
    if (!r && follower_bytes) {
        r = allocate(m, follower_bytes, (void **)&s->follower_targets);
        if (!r)
            memset(s->follower_targets, 0xff, follower_bytes);
    }
    if (!r)
        r = allocate(m, marks, (void **)&s->marked);
    if (!r)
        r = allocate(m, source_bytes, (void **)&s->sources);
    if (!r)
        r = gb_binding_executor_create(&s->executor, output_bytes, text_budget);
    if (!r)
        r = gb_binding_executor_reserve(s->executor, p->max_sources, p->max_cells);
    if (r) {
        gb_presentation_state_destroy(&s);
        return r;
    }
    s->executor_bytes = executor_bytes;
    m->used += executor_bytes;
    *out = s;
    return 0;
}
int gb_presentation_begin(struct gb_presentation_state *s, struct gb_view_snapshot *snapshot)
{
    if (!s || !snapshot)
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    if (gb_view_snapshot_program(snapshot) != s->program->view ||
        gb_view_snapshot_topology(snapshot) !=
            gb_style_sheet_topology(gb_box_tree_styles(s->program->tree)))
        return -EXDEV;
    if (snapshot == s->input && !s->external_dirty)
        return 1;
    gb_view_snapshot_acquire(snapshot);
    s->pending_input = snapshot;
    s->anchor_at = 0;
    s->anchor_dirty = s->program->anchors && !s->current;
    s->anchor = gb_presentation_anchor(s->current);
    s->edit_node = gb_presentation_edit_node(s->current);
    s->source_at = 0;
    s->consumer_at = s->initial_at = 0;
    s->error = (struct gb_style_error){0};
    s->phase = MARK;
    s->visual_changed = s->external_dirty;
    s->provider_checked = false;
    return 0;
}
static int stage_snapshot_providers(struct gb_presentation_state *s)
{
    if (s->provider_checked)
        return 0;
    s->provider_checked = true;
    struct gb_presentation_program *p = s->program;
    if (!p->providers)
        return 0;
    uint32_t nsources = gb_view_program_sources(p->view);
    const struct gb_binding_source *next = gb_view_snapshot_sources(s->pending_input);
    const struct gb_binding_source *old = s->input ? gb_view_snapshot_sources(s->input) : nullptr;
    for (uint64_t k = 0; k < p->providers; ++k) {
        uint32_t slot = p->provider_meta[k].source_slot;
        if (s->provider_binding[k] >= PROVIDER_EXTERNAL || slot >= nsources)
            continue;
        bool changed = !old || old[slot].model != next[slot].model ||
                       gb_view_snapshot_source_owner(s->input, slot) !=
                           gb_view_snapshot_source_owner(s->pending_input, slot);
        if (!changed)
            continue;
        struct subtree_output out = {.memory = s->memory};
        uint64_t first = p->provider_meta[k].projection;
        int r = 0;
        if (s->provider_binding[first] == PROVIDER_STAGED) {
            out.blob = s->staged_providers[first];
            blob_acquire(out.blob);
        } else
            r = build_model_subtree(next[slot].model, &p->provider_meta[k].options, &out);
        if (r) {
            uint32_t def_id = gb_view_node_definition(&p->nodes[p->provider_meta[k].view]);
            uint32_t usage =
                gb_declarations_node(gb_view_program_declarations(p->view), def_id)->source;
            return fail(&s->error, r, usage, usage);
        }
        s->staged_providers[k] = out.blob;
        s->provider_binding[k] = PROVIDER_STAGED;
        s->visual_changed = true;
    }
    return 0;
}
static int mark(struct gb_presentation_state *s)
{
    struct gb_presentation_program *p = s->program;
    if (!s->input) {
        if (s->initial_at == p->contents) {
            int r = stage_snapshot_providers(s);
            if (!r)
                s->phase = EVALUATE;
            return r;
        }
        uint64_t text = s->initial_at++, node = p->content_views[text];
        const struct gb_decl_node *definition = gb_declarations_node(
            gb_view_program_declarations(p->view), gb_view_node_definition(&p->nodes[node]));
        if (definition->flags & GB_NODE_CONTENT_PLAN)
            return enqueue(s, text);
        if (image_content(p, text))
            return enqueue(s, text);
        return 0;
    }
    if (s->external_dirty) {
        for (uint64_t i = 0; i < p->images; ++i) {
            uint64_t content = index_at(p->image_contents, i, p->wide);
            uint64_t v = p->content_views[content];
            const struct gb_decl_node *definition = gb_declarations_node(
                gb_view_program_declarations(p->view), gb_view_node_definition(&p->nodes[v]));
            if (!(definition->flags & GB_NODE_CONTENT_PLAN) &&
                s->static_images[i] != value_at(s->current, content)) {
                int r = enqueue(s, content);
                if (r)
                    return r;
            }
        }
    }
    if (s->source_at == gb_view_program_sources(p->view)) {
        int r = stage_snapshot_providers(s);
        if (!r)
            s->phase = EVALUATE;
        return r;
    }
    const struct gb_binding_source *old = gb_view_snapshot_sources(s->input),
                                   *next = gb_view_snapshot_sources(s->pending_input);
    uint32_t source = s->source_at;
    if (old[source].model == next[source].model && old[source].stale == next[source].stale &&
        gb_view_snapshot_source_owner(s->input, source) ==
            gb_view_snapshot_source_owner(s->pending_input, source)) {
        ++s->source_at;
        return 0;
    }
    const uint64_t *texts;
    uint64_t count;
    int r = gb_view_topology_consumers(gb_view_snapshot_topology(s->pending_input), source, &texts,
                                       &count);
    if (r)
        return r;
    if (s->consumer_at == count) {
        ++s->source_at;
        s->consumer_at = 0;
        return 0;
    }
    return enqueue(s, texts[s->consumer_at++]);
}
static int remember_caret(struct gb_presentation_state *s, uint64_t text, uint64_t view)
{
    struct gb_presentation_program *p = s->program;
    if (!p->anchors)
        return 0;
    const struct gb_decl_node *n = gb_declarations_node(gb_view_program_declarations(p->view),
                                                        gb_view_node_definition(&p->nodes[view]));
    if (!(n->flags & GB_NODE_IME_CELL))
        return 0;
    uint64_t value = 0;
    int r = gb_binding_executor_u64(s->executor, n->text.caret_cell, &value);
    if (r < 0)
        return r;
    value = r && value <= UINT32_MAX ? value + 1 : 0;
    uint64_t low = 0, high = p->anchors;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        if (index_at(p->anchor_contents, mid, p->wide) < text)
            low = mid + 1;
        else
            high = mid;
    }
    if (low == p->anchors || index_at(p->anchor_contents, low, p->wide) != text)
        return -EPROTO;
    struct caret_value *c = &s->caret_values[low];
    if (c->value != value) {
        c->prior = c->value;
        c->value = value;
        c->undo = s->undo;
        s->undo = low + 1;
    }
    return 0;
}
static int anchor_step(struct gb_presentation_state *s)
{
    struct gb_presentation_program *p = s->program;
    if (s->anchor_at == p->anchors) {
        s->anchor_dirty = false;
        s->phase = EVALUATE;
        return 0;
    }
    uint64_t slot = s->anchor_at++, content = index_at(p->anchor_contents, slot, p->wide),
             view = p->content_views[content];
    uint32_t definition = gb_view_node_definition(&p->nodes[view]);
    const struct gb_declarations *d = gb_view_program_declarations(p->view);
    const struct gb_decl_node *n = gb_declarations_node(d, definition);
    struct gb_bytes text;
    int r = gb_declarations_text_literal(d, definition, &text);
    if (r == -ENODATA)
        text = gb_text_snapshot_bytes(value_at(s->candidate ? s->candidate : s->current, content));
    else if (r)
        return r;
    uint64_t at = text.length;
    if (n->flags & GB_NODE_IME_CELL) {
        if (!s->caret_values[slot].value)
            return 0;
        at = s->caret_values[slot].value - 1;
    }
    if (at > UINT32_MAX || (at > text.length && !(n->flags & GB_NODE_IME_SPACES)) ||
        (at < text.length && (text.data[at] & 0xc0) == 0x80))
        return 0;
    s->anchor = (struct gb_text_anchor){p->nodes[view].identity,
                                        at < text.length ? (uint32_t)at : text.length,
                                        at > text.length ? (uint32_t)at - text.length : 0};
    s->edit_node = view;
    s->anchor_dirty = false;
    s->phase = EVALUATE;
    return 0;
}
static int publish(struct gb_presentation_state *s)
{
    bool any_staged = false;
    for (uint64_t i = 0; s->provider_binding && i < s->program->providers; ++i)
        any_staged |= s->provider_binding[i] == PROVIDER_STAGED;
    if (!s->candidate &&
        (!s->current || s->program->interactive || s->external_dirty || any_staged)) {
        int r = candidate(s);
        if (r)
            return r;
        s->phase = COPY_DIRECTORY;
        return 0;
    }
    bool visual = !s->current || s->visual_changed;
    int result = s->candidate ? (visual ? 2 : 3) : 1;
    if (s->candidate) {
        s->candidate->anchor = s->anchor;
        s->candidate->edit_node = s->edit_node;
        if (!s->candidate->anchor.identity && s->program->text_actions && s->program->providers) {
            for (uint64_t k = 0; k < s->program->providers; ++k) {
                uint64_t pview = s->program->provider_meta[k].view, powner = 0;
                uint32_t paction = 0;
                if (gb_view_snapshot_match_action(s->pending_input, pview, GB_TRIGGER_TEXT_COMMIT,
                                                  UINT32_MAX, &powner, &paction) > 0) {
                    s->candidate->edit_node = pview;
                    s->candidate->anchor =
                        (struct gb_text_anchor){.identity = s->program->nodes[pview].identity};
                    break;
                }
            }
        }
        if (s->program->text_actions) {
            struct edit_route route = {};
            const uint32_t *sources;
            int matched = gb_view_snapshot_match_action(s->pending_input, s->candidate->edit_node,
                                                        GB_TRIGGER_TEXT_COMMIT, UINT32_MAX,
                                                        &route.owner, &route.action);
            if (matched < 0)
                return matched;
            if (matched) {
                int prepared = gb_view_program_action_sources(s->program->view, route.action,
                                                              &route.slot, &sources);
                if (prepared)
                    return prepared;
            }
            if (!matched || gb_view_snapshot_sources(s->pending_input)[route.slot].stale ||
                !gb_view_snapshot_source_owner(s->pending_input, route.slot))
                route.action = GB_SCHEMA_NONE;
            memcpy(s->candidate->blocks + directories(s->program), &route, sizeof(route));
        }
        int r = visual ? gb_epoch_reserve(s->epochs, 1, &s->candidate->revision) : 0;
        if (r)
            return r;
        if (!visual)
            s->candidate->revision = s->current->revision;
        struct gb_presentation_snapshot *old = s->current;
        s->current = s->candidate;
        s->candidate = nullptr;
        gb_presentation_snapshot_release(old);
    }
    for (uint64_t i = 0; s->provider_binding && i < s->program->providers; ++i) {
        if (s->provider_binding[i] == PROVIDER_STAGED) {
            blob_release(s->memory, s->providers[i]);
            s->providers[i] = s->staged_providers[i];
            s->staged_providers[i] = nullptr;
            s->provider_binding[i] = PROVIDER_SNAPSHOT;
        }
    }
    s->external_dirty = false;
    s->undo = 0;
    clear_work(s);
    gb_view_snapshot_release(s->input);
    s->input = s->pending_input;
    s->pending_input = nullptr;
    s->phase = IDLE;
    return result;
}
int gb_presentation_progress(struct gb_presentation_state *s, uint32_t steps)
{
    if (!s)
        return -EINVAL;
    if (s->phase == IDLE)
        return 1;
    int r = 0;
    while (steps-- && !r) {
        if (s->phase == MARK)
            r = mark(s);
        else if (s->phase == COPY_DIRECTORY) {
            size_t index = s->candidate->initialized;
            if (index == directories(s->program)) {
                s->phase = s->at < s->queue_count ? STORE_VALUE : EVALUATE;
                continue;
            }
            struct content_block *block = s->current ? s->current->blocks[index] : nullptr;
            block_acquire(block);
            s->candidate->blocks[index] = block;
            ++s->candidate->initialized;
        } else if (s->phase == STORE_VALUE) {
            r = store_value(s);
            if (!r) {
                ++s->at;
                s->phase = EVALUATE;
            }
        } else if (s->phase == ANCHOR)
            r = anchor_step(s);
        else if (s->at == s->queue_count && s->anchor_dirty) {
            s->anchor = (struct gb_text_anchor){};
            s->edit_node = 0;
            s->phase = ANCHOR;
        } else if (s->at == s->queue_count)
            r = publish(s);
        else {
            uint64_t text = s->queue[s->at], node = s->program->content_views[text];
            if (image_content(s->program, text)) {
                const struct gb_decl_node *definition =
                    gb_declarations_node(gb_view_program_declarations(s->program->view),
                                         gb_view_node_definition(&s->program->nodes[node]));
                struct gb_pixel_asset *asset = nullptr;
                if (definition->flags & GB_NODE_CONTENT_PLAN)
                    r = gb_view_snapshot_image(s->pending_input, node, &asset);
                else {
                    for (uint64_t ii = 0; ii < s->program->images; ++ii) {
                        if (index_at(s->program->image_contents, ii, s->program->wide) == text) {
                            asset = s->static_images[ii];
                            break;
                        }
                    }
                }
                if (!r && asset) {
                    const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
                    if (!family)
                        r = -EPROTO;
                    else if (definition->image.representation != GB_PIXEL_AUTO &&
                             definition->image.representation >= family->count)
                        r = -ERANGE;
                }
                if (!r && asset == value_at(s->current, text))
                    ++s->at;
                else if (!r) {
                    s->pending_value = asset;
                    value_acquire(s->program, text, asset);
                    if (!s->candidate) {
                        r = candidate(s);
                        if (!r)
                            s->phase = COPY_DIRECTORY;
                    } else
                        s->phase = STORE_VALUE;
                }
            } else if (!s->evaluating) {
                struct gb_decl_content_program code;
                const uint32_t *slots;
                uint64_t row;
                r = gb_view_snapshot_binding(s->pending_input, node, &code, &slots, &row);
                if (!r)
                    r = gb_view_snapshot_binding_sources(s->pending_input, node, s->sources,
                                                         code.program.source_count);
                if (!r)
                    r = gb_binding_executor_begin(
                        s->executor, &code.program, code.program.requires_row, row, s->sources,
                        code.program.source_count, value_at(s->current, text));
                if (!r)
                    s->evaluating = true;
            } else {
                int evaluated = gb_binding_progress(s->executor);
                if (evaluated < 0)
                    r = evaluated;
                else if (evaluated) {
                    s->evaluating = false;
                    if ((r = remember_caret(s, text, node)))
                        continue;
                    if (evaluated == 1)
                        ++s->at;
                    else {
                        s->pending_value = gb_binding_snapshot(s->executor);
                        if (!s->candidate) {
                            r = candidate(s);
                            if (!r)
                                s->phase = COPY_DIRECTORY;
                        } else
                            s->phase = STORE_VALUE;
                    }
                }
            }
            if (r) {
                uint32_t definition = gb_view_node_definition(&s->program->nodes[node]);
                uint32_t usage =
                    gb_declarations_node(gb_view_program_declarations(s->program->view), definition)
                        ->source;
                fail(&s->error, r, usage, usage);
            }
        }
    }
    if (r < 0) {
        if (!s->error.error)
            fail(&s->error, r, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        gb_presentation_cancel(s);
    }
    return r;
}
int gb_presentation_bind_static_image(struct gb_presentation_state *s, uint64_t view_node,
                                      struct gb_pixel_asset *asset)
{
    if (!s)
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    struct gb_presentation_program *p = s->program;
    uint64_t found = UINT64_MAX;
    for (uint64_t i = 0; i < p->images; ++i) {
        uint64_t content = index_at(p->image_contents, i, p->wide);
        if (p->content_views[content] == view_node) {
            found = i;
            break;
        }
    }
    if (found == UINT64_MAX)
        return -ENOENT;
    const struct gb_decl_node *definition = gb_declarations_node(
        gb_view_program_declarations(p->view), gb_view_node_definition(&p->nodes[view_node]));
    if (definition->flags & GB_NODE_CONTENT_PLAN)
        return -EINVAL;
    if (asset) {
        const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
        if (!family)
            return -EPROTO;
        if (definition->image.representation != GB_PIXEL_AUTO &&
            definition->image.representation >= family->count)
            return -ERANGE;
    }
    if (s->static_images[found] == asset)
        return 0;
    gb_pixel_asset_acquire(asset);
    gb_pixel_asset_release(s->static_images[found]);
    s->static_images[found] = asset;
    s->external_dirty = true;
    return 0;
}
static int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}
static void put_f32_wire(uint8_t *p, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    gb_put_u32(p, bits);
}
static int decode_hex_gwp1(struct gb_bytes s, struct subtree_output *out)
{
    trim_ws(&s);
    if (!s.length) {
        return 0;
    }
    if (s.length >= 5 && ascii_ieq((struct gb_bytes){s.data, 5}, "gwp1:")) {
        s.data += 5;
        s.length -= 5;
        trim_ws(&s);
    } else if (s.length >= 2 && s.data[0] == '0' && (s.data[1] == 'x' || s.data[1] == 'X')) {
        s.data += 2;
        s.length -= 2;
        trim_ws(&s);
    }
    uint32_t nibbles = 0;
    for (uint32_t i = 0; i < s.length; ++i) {
        uint8_t c = s.data[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            continue;
        if (hex_nibble(c) < 0)
            return -EPROTO;
        ++nibbles;
    }
    if (nibbles & 1u)
        return -EPROTO;
    uint32_t blen = nibbles / 2u;
    if (!blen) {
        return 0;
    }
    int r = subtree_allocate(out, blen);
    if (r)
        return r;
    uint32_t out_i = 0;
    int hi = -1;
    for (uint32_t i = 0; i < s.length; ++i) {
        uint8_t c = s.data[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            continue;
        int v = hex_nibble(c);
        if (hi < 0)
            hi = v;
        else {
            out->data[out_i++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    return 0;
}
static struct gb_linear_color parse_span_color(const struct gb_model *m, uint32_t row, uint32_t col,
                                               bool has_col, struct gb_linear_color fallback)
{
    if (!has_col)
        return fallback;
    struct gb_model_value v;
    if (gb_model_get(m, row, col, &v) || !v.present || v.kind != GB_VALUE_TEXT || !v.text.length)
        return fallback;
    struct gb_config_value cv = {.kind = GB_CONFIG_STRING, .text = v.text};
    struct gb_linear_color lin;
    uint32_t dummy_srgb;
    bool dummy_wide;
    if (gb_style_linear_color(cv, &lin, &dummy_srgb, &dummy_wide))
        return fallback;
    return lin;
}
static bool span_flag(const struct gb_model *m, uint32_t row, uint32_t col, bool has_col)
{
    if (!has_col)
        return false;
    struct gb_model_value v;
    return !gb_model_get(m, row, col, &v) && v.present && v.kind == GB_VALUE_BOOL && v.boolean;
}
static int synthesize_spans_gwp1(const struct gb_model *m,
                                 const struct gb_provider_model_options *opts, uint32_t c_row,
                                 uint32_t c_scol, uint32_t c_ecol, uint32_t c_text,
                                 struct subtree_output *out)
{
    uint32_t c_fg = 0, c_bg = 0, c_bold = 0, c_ital = 0, c_under = 0, c_dim = 0, c_hasbg = 0,
             c_sel = 0, c_cur = 0;
    bool h_fg = !gb_model_find_column(m, GB_BYTES_LITERAL("fg"), &c_fg);
    bool h_bg = !gb_model_find_column(m, GB_BYTES_LITERAL("bg"), &c_bg);
    bool h_bold = !gb_model_find_column(m, GB_BYTES_LITERAL("bold"), &c_bold);
    bool h_ital = !gb_model_find_column(m, GB_BYTES_LITERAL("italic"), &c_ital);
    bool h_under = !gb_model_find_column(m, GB_BYTES_LITERAL("underline"), &c_under);
    bool h_dim = !gb_model_find_column(m, GB_BYTES_LITERAL("dim"), &c_dim);
    bool h_hasbg = !gb_model_find_column(m, GB_BYTES_LITERAL("has_bg"), &c_hasbg);
    bool h_sel = !gb_model_find_column(m, GB_BYTES_LITERAL("selected"), &c_sel);
    bool h_cur = !gb_model_find_column(m, GB_BYTES_LITERAL("cursor"), &c_cur);

    float font_sz = (opts && opts->font_size > 0.0f) ? opts->font_size : 13.0f;
    float cell_w = (opts && opts->cell_width > 0.0f) ? opts->cell_width : font_sz * 0.6f;
    float line_h = (opts && opts->line_height > 0.0f) ? opts->line_height : ceilf(font_sz * 1.38f);
    float y_pad = fmaxf(0.0f, floorf((line_h - font_sz * 1.2f) * 0.5f));

    uint32_t nrows = gb_model_rows(m);
    uint64_t max_row = (opts && opts->rows) ? opts->rows : 1;
    uint64_t max_col = (opts && opts->columns) ? opts->columns : 1;
    bool found_cur = opts && opts->has_cursor;
    uint32_t cur_row = found_cur ? opts->cursor_row : 0;
    uint32_t cur_col = found_cur ? opts->cursor_col : 0;
    uint32_t fallback_row = 0, fallback_col = 0;
    uint32_t bg_cmds = 0, fg_cmds = 0, tbytes = 0;
    for (uint32_t i = 0; i < nrows; ++i) {
        struct gb_model_value vr, vs, ve, vt;
        if (gb_model_get(m, i, c_row, &vr) || gb_model_get(m, i, c_scol, &vs) ||
            gb_model_get(m, i, c_ecol, &ve) || gb_model_get(m, i, c_text, &vt))
            return -EPROTO;
        if (!vr.present || !vs.present || !ve.present || !vt.present || vr.kind != GB_VALUE_U64 ||
            vs.kind != GB_VALUE_U64 || ve.kind != GB_VALUE_U64 || vt.kind != GB_VALUE_TEXT)
            return -EPROTO;
        if (ve.integer < vs.integer || vr.integer > UINT32_MAX || ve.integer > UINT32_MAX)
            return -ERANGE;
        if (vr.integer + 1 > max_row)
            max_row = vr.integer + 1;
        if (ve.integer > max_col)
            max_col = ve.integer;
        if (vr.integer >= fallback_row) {
            fallback_row = (uint32_t)vr.integer;
            fallback_col = (uint32_t)ve.integer;
        }
        if (!found_cur && h_cur) {
            struct gb_model_value vc;
            if (!gb_model_get(m, i, c_cur, &vc) && vc.present) {
                if (vc.kind == GB_VALUE_BOOL && vc.boolean) {
                    found_cur = true;
                    cur_row = (uint32_t)vr.integer;
                    cur_col = (uint32_t)vs.integer;
                } else if (vc.kind == GB_VALUE_U64 && vc.integer <= UINT32_MAX) {
                    found_cur = true;
                    cur_row = (uint32_t)vr.integer;
                    cur_col = (uint32_t)vc.integer;
                }
            }
        }
        bool draw_bg = span_flag(m, i, c_hasbg, h_hasbg) || span_flag(m, i, c_sel, h_sel);
        if (draw_bg && ve.integer > vs.integer)
            ++bg_cmds;
        if (vt.text.length) {
            if (ckd_add(&tbytes, tbytes, vt.text.length))
                return -EOVERFLOW;
            ++fg_cmds;
        }
    }
    if (!found_cur) {
        cur_row = fallback_row;
        cur_col = fallback_col;
    }
    float span_width = (float)max_col * cell_w, span_height = (float)max_row * line_h;
    if ((uint64_t)cur_row + 1 > max_row)
        max_row = (uint64_t)cur_row + 1;
    if ((uint64_t)cur_col + 1 > max_col)
        max_col = (uint64_t)cur_col + 1;
    uint64_t cmds = (uint64_t)bg_cmds + fg_cmds;
    uint64_t total = GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node) +
                     cmds * sizeof(struct gb_provider_cmd) + tbytes + 16;
    if (total > UINT32_MAX)
        return -EOVERFLOW;
    int r = subtree_allocate(out, (uint32_t)total);
    if (r)
        return r;
    uint8_t *buf = out->data;

    if (out->blob) {
        out->blob->span_width = span_width;
        out->blob->span_height = span_height;
    }
    float grid_w = (float)max_col * cell_w;
    float grid_h = (float)max_row * line_h;
    gb_put_u32(buf, GB_PROVIDER_SUBTREE_MAGIC);
    gb_put_u32(buf + 4, GB_PROVIDER_SUBTREE_HAS_CARET);
    put_f32_wire(buf + 8, 0.0f);
    put_f32_wire(buf + 12, grid_w);
    put_f32_wire(buf + 16, grid_w);
    put_f32_wire(buf + 20, 0.0f);
    put_f32_wire(buf + 24, grid_h);
    put_f32_wire(buf + 28, grid_h);
    put_f32_wire(buf + 32, 0.0f);
    put_f32_wire(buf + 36, font_sz);
    gb_put_u32(buf + 40, 1u);
    gb_put_u32(buf + 44, (uint32_t)cmds);
    gb_put_u32(buf + 48, tbytes);
    gb_put_u32(buf + 52, 0);

    struct gb_provider_node root = {
        .parent = UINT32_MAX, .width = grid_w, .height = grid_h, .clip = 1u};
    memcpy(buf + GB_PROVIDER_SUBTREE_HEADER, &root, sizeof(root));

    uint8_t *cmd_base = buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(root);
    uint8_t *txt_base = cmd_base + (size_t)cmds * sizeof(struct gb_provider_cmd);
    struct gb_linear_color def_fg = {0.88f, 0.88f, 0.88f, 1.0f};
    struct gb_linear_color def_bg = {0.008f, 0.01f, 0.015f, 1.0f};

    uint32_t background = 0, foreground = bg_cmds, toff = 0;
    for (uint32_t i = 0; i < nrows; ++i) {
        struct gb_model_value vr, vs, ve, vt;
        (void)gb_model_get(m, i, c_row, &vr);
        (void)gb_model_get(m, i, c_scol, &vs);
        (void)gb_model_get(m, i, c_ecol, &ve);
        (void)gb_model_get(m, i, c_text, &vt);
        bool draw_bg = span_flag(m, i, c_hasbg, h_hasbg) || span_flag(m, i, c_sel, h_sel);
        if (draw_bg && ve.integer > vs.integer) {
            struct gb_provider_cmd rc = {.node = 0,
                                         .kind = GB_PROV_CMD_RECT | GB_PROV_STYLE_PIXEL_SNAP,
                                         .x = (float)vs.integer * cell_w,
                                         .y = (float)vr.integer * line_h,
                                         .w = (float)(ve.integer - vs.integer) * cell_w,
                                         .h = line_h,
                                         .color = parse_span_color(m, i, c_bg, h_bg, def_bg)};
            memcpy(cmd_base + (size_t)background++ * sizeof(rc), &rc, sizeof(rc));
        }
        if (!vt.text.length)
            continue;
        uint32_t kind = GB_PROV_CMD_TEXT | GB_PROV_STYLE_MONO | GB_PROV_STYLE_PIXEL_SNAP;
        if (span_flag(m, i, c_bold, h_bold))
            kind |= GB_PROV_STYLE_BOLD;
        if (span_flag(m, i, c_ital, h_ital))
            kind |= GB_PROV_STYLE_ITALIC;
        if (span_flag(m, i, c_under, h_under))
            kind |= GB_PROV_STYLE_UNDERLINE;
        struct gb_linear_color fg = parse_span_color(m, i, c_fg, h_fg, def_fg);
        if (span_flag(m, i, c_dim, h_dim)) {
            fg.r *= 0.5f;
            fg.g *= 0.5f;
            fg.b *= 0.5f;
        }
        memcpy(txt_base + toff, vt.text.data, vt.text.length);
        struct gb_provider_cmd tc = {.node = 0,
                                     .kind = kind,
                                     .x = (float)vs.integer * cell_w,
                                     .y = (float)vr.integer * line_h + y_pad,
                                     .w = (float)(ve.integer - vs.integer) * cell_w,
                                     .h = line_h,
                                     .radius = font_sz,
                                     .color = fg,
                                     .text_offset = toff,
                                     .text_len = vt.text.length};
        toff += vt.text.length;
        memcpy(cmd_base + (size_t)foreground++ * sizeof(tc), &tc, sizeof(tc));
    }
    uint8_t *caret_base = buf + total - 16u;
    put_f32_wire(caret_base, (float)cur_col * cell_w);
    put_f32_wire(caret_base + 4, (float)cur_row * line_h);
    put_f32_wire(caret_base + 8, cell_w);
    put_f32_wire(caret_base + 12, line_h);
    return 0;
}
static int decode_model_subtree(const struct gb_model *model,
                                const struct gb_provider_model_options *options,
                                struct subtree_output *out)
{
    if (!model)
        return 0;
    uint32_t c_gwp = 0;
    if (!gb_model_find_column(model, GB_BYTES_LITERAL("gwp1"), &c_gwp) ||
        !gb_model_find_column(model, GB_BYTES_LITERAL("subtree"), &c_gwp)) {
        if (!gb_model_rows(model))
            return 0;
        uint32_t row = 0;
        if (options && options->has_row_id) {
            int fr = gb_model_find_row(model, options->row_id, &row);
            if (fr)
                return fr == -ENOENT ? 0 : fr;
        }
        struct gb_model_value val;
        int r = gb_model_get(model, row, c_gwp, &val);
        if (r)
            return r;
        if (!val.present)
            return 0;
        if (val.kind != GB_VALUE_TEXT)
            return -EPROTOTYPE;
        return decode_hex_gwp1(val.text, out);
    }
    uint32_t c_row = 0, c_scol = 0, c_ecol = 0, c_text = 0;
    if (!gb_model_find_column(model, GB_BYTES_LITERAL("row"), &c_row) &&
        !gb_model_find_column(model, GB_BYTES_LITERAL("start_col"), &c_scol) &&
        !gb_model_find_column(model, GB_BYTES_LITERAL("end_col"), &c_ecol) &&
        !gb_model_find_column(model, GB_BYTES_LITERAL("text"), &c_text))
        return synthesize_spans_gwp1(model, options, c_row, c_scol, c_ecol, c_text, out);
    return -EPROTOTYPE;
}
static int build_model_subtree(const struct gb_model *model,
                               const struct gb_provider_model_options *options,
                               struct subtree_output *out)
{
    int r = decode_model_subtree(model, options, out);
    if (!r)
        r = gb_provider_subtree_validate((struct gb_bytes){out->data, out->length});
    if (r) {
        if (out->memory)
            blob_release(out->memory, out->blob);
        else
            free(out->data);
        out->blob = nullptr;
        out->data = nullptr;
        out->length = 0;
    }
    return r;
}
int gb_provider_subtree_from_model(const struct gb_model *model,
                                   const struct gb_provider_model_options *options,
                                   uint8_t **out_data, uint32_t *out_length)
{
    if (!out_data || !out_length)
        return -EINVAL;
    struct subtree_output out = {};
    int r = build_model_subtree(model, options, &out);
    *out_data = out.data;
    *out_length = out.length;
    return r;
}

static int provider_slot(struct gb_presentation_state *s, uint64_t view, uint64_t *slot)
{
    if (!s)
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    const struct gb_presentation_program *p = s->program;
    uint64_t box = gb_box_tree_owner(p->tree, view);
    if (box >= p->input.count || gb_view_node_kind(&p->nodes[view]) != GB_VIEW_PROVIDER)
        return -ENOENT;
    *slot = index_at(p->node_data, box, p->wide);
    return 0;
}
static void install_provider(struct gb_presentation_state *s, uint64_t slot,
                             struct provider_blob *blob)
{
    s->external_dirty |=
        s->providers[slot] != blob || s->provider_binding[slot] != PROVIDER_EXTERNAL;
    blob_release(s->memory, s->providers[slot]);
    s->providers[slot] = blob;
    s->provider_binding[slot] = PROVIDER_EXTERNAL;
}
static int move_span_cursor(struct provider_blob *old, const struct gb_provider_cursor *cursor,
                            struct subtree_output *out)
{
    if (!old || old->span_width == 0.0f) {
        blob_acquire(old);
        out->blob = old;
        return 0;
    }
    float caret[4] = {};
    if (old->length < GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node) + 16 ||
        !gb_provider_view_caret((struct gb_provider_view){{old->data, old->length}}, caret))
        return -EINVAL;
    float x = (float)cursor->column * caret[2], y = (float)cursor->row * caret[3];
    float width = fmaxf(old->span_width, (float)((uint64_t)cursor->column + 1) * caret[2]);
    float height = fmaxf(old->span_height, (float)((uint64_t)cursor->row + 1) * caret[3]);
    if (!isfinite(width) || !isfinite(height))
        return -ERANGE;
    int r = subtree_allocate(out, old->length);
    if (r)
        return r;
    if (out->blob) {
        out->blob->span_width = old->span_width;
        out->blob->span_height = old->span_height;
    }
    memcpy(out->data, old->data, old->length);
    put_f32_wire(out->data + 12, width);
    put_f32_wire(out->data + 16, width);
    put_f32_wire(out->data + 24, height);
    put_f32_wire(out->data + 28, height);
    uint8_t *root = out->data + GB_PROVIDER_SUBTREE_HEADER;
    put_f32_wire(root + offsetof(struct gb_provider_node, width), width);
    put_f32_wire(root + offsetof(struct gb_provider_node, height), height);
    put_f32_wire(out->data + old->length - 16, x);
    put_f32_wire(out->data + old->length - 12, y);
    return 0;
}
int gb_presentation_set_provider_models(struct gb_presentation_state *s, const uint64_t *views,
                                        size_t count, const struct gb_model *model,
                                        const struct gb_provider_cursor *cursor,
                                        enum gb_provider_update_kind kind,
                                        struct gb_provider_update *result)
{
    if (!result || (!views && count) || !s || (unsigned)kind > GB_PROVIDER_MODEL_RETRY)
        return -EINVAL;
    *result = (struct gb_provider_update){};
    if (s->phase != IDLE)
        return -EBUSY;
    int first_error = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t slot;
        int r = provider_slot(s, views[i], &slot);
        if (!r) {
            if (kind == GB_PROVIDER_MODEL_RETRY && s->provider_binding[slot] != PROVIDER_RETRY)
                continue;
            const struct provider_meta *meta = &s->program->provider_meta[slot];
            struct subtree_output out = {.memory = s->memory};
            if (count > 1 && s->staged_providers[meta->projection]) {
                out.blob = s->staged_providers[meta->projection];
                blob_acquire(out.blob);
            } else if (kind == GB_PROVIDER_CURSOR_MOVE && cursor &&
                       s->provider_binding[slot] == PROVIDER_EXTERNAL)
                r = move_span_cursor(s->providers[slot], cursor, &out);
            else {
                struct gb_provider_model_options opts = meta->options;
                if (cursor) {
                    opts.cursor_row = cursor->row;
                    opts.cursor_col = cursor->column;
                    opts.has_cursor = true;
                }
                r = build_model_subtree(model, &opts, &out);
            }
            if (!r) {
                install_provider(s, slot, out.blob);
                if (count > 1)
                    s->staged_providers[meta->projection] = out.blob;
                ++result->applied;
            } else {
                bool retry = r == -ENOMEM || r == -ENOSPC;
                s->provider_binding[slot] = retry ? PROVIDER_RETRY : PROVIDER_INVALID;
                result->retryable |= retry;
            }
        }
        if (r && !first_error) {
            first_error = r;
            result->rejected_view = views[i];
        }
    }
    /* Idle states have no staged snapshot. These borrowers live only for this batch. */
    if (count > 1)
        for (size_t i = 0; i < count; ++i) {
            uint64_t slot;
            if (!provider_slot(s, views[i], &slot))
                s->staged_providers[s->program->provider_meta[slot].projection] = nullptr;
        }
    return first_error;
}
int gb_presentation_set_provider_model(struct gb_presentation_state *s, uint64_t view_node,
                                       const struct gb_model *model,
                                       const struct gb_provider_cursor *cursor)
{
    struct gb_provider_update result;
    return gb_presentation_set_provider_models(s, &view_node, 1, model, cursor,
                                               GB_PROVIDER_MODEL_REPLACE, &result);
}
int gb_presentation_set_provider_subtree(struct gb_presentation_state *s, uint64_t view_node,
                                         struct gb_bytes subtree)
{
    if (subtree.length && !subtree.data)
        return -EINVAL;
    uint64_t slot;
    int r = provider_slot(s, view_node, &slot);
    if (r)
        return r;
    r = gb_provider_subtree_validate(subtree);
    if (r)
        return r;
    struct subtree_output out = {.memory = s->memory};
    if (subtree.length) {
        r = subtree_allocate(&out, subtree.length);
        if (r)
            return r;
        memcpy(out.data, subtree.data, subtree.length);
    }
    install_provider(s, slot, out.blob);
    return 0;
}
bool gb_presentation_busy(const struct gb_presentation_state *s)
{
    return s && s->phase != IDLE;
}
struct gb_style_error gb_presentation_error(const struct gb_presentation_state *s)
{
    return s ? s->error : (struct gb_style_error){-EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE};
}
size_t gb_presentation_allocation(const struct gb_presentation_state *s)
{
    return s ? s->memory->used : 0;
}
struct gb_presentation_snapshot *gb_presentation_capture(struct gb_presentation_state *s)
{
    struct gb_presentation_snapshot *snapshot = s ? s->current : nullptr;
    gb_presentation_snapshot_acquire(snapshot);
    return snapshot;
}
uint64_t gb_presentation_revision(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? snapshot->revision : 0;
}
struct gb_text_anchor gb_presentation_anchor(const struct gb_presentation_snapshot *s)
{
    return s ? s->anchor : (struct gb_text_anchor){};
}
uint64_t gb_presentation_edit_node(const struct gb_presentation_snapshot *s)
{
    return s ? s->edit_node : 0;
}
struct gb_text_target gb_presentation_text_target(const struct gb_presentation_snapshot *s,
                                                  uint64_t *owner)
{
    if (!s || !s->program->text_actions)
        return (struct gb_text_target){};
    struct edit_route r;
    memcpy(&r, s->blocks + directories(s->program), sizeof(r));
    if (r.action == GB_SCHEMA_NONE)
        return (struct gb_text_target){};
    if (owner)
        *owner = r.owner;
    const struct gb_declarations *d = gb_view_program_declarations(s->program->view);
    return (struct gb_text_target){s->program->view,
                                   s->program->nodes[r.owner].identity,
                                   gb_view_snapshot_source_owner(s->input, r.slot),
                                   r.action,
                                   s->anchor.identity != 0,
                                   (uint8_t)gb_declarations_action(d, r.action)->purpose};
}
uint64_t gb_presentation_semantic_revision(const struct gb_presentation_snapshot *snapshot)
{
    return !snapshot         ? 0
           : snapshot->input ? gb_view_snapshot_revision(snapshot->input)
                             : snapshot->revision;
}
struct gb_view_snapshot *gb_presentation_input(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? snapshot->input : nullptr;
}
uint64_t gb_presentation_box_count(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? snapshot->program->input.count : 0;
}
uint64_t gb_presentation_source_count(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? gb_view_topology_count(
                          gb_style_sheet_topology(gb_box_tree_styles(snapshot->program->tree)))
                    : 0;
}
uint64_t gb_presentation_action_box(const struct gb_presentation_snapshot *snapshot, uint64_t node)
{
    return snapshot ? gb_box_tree_owner(snapshot->program->tree, node) : UINT64_MAX;
}
void gb_presentation_state_destroy(struct gb_presentation_state **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_presentation_state *s = *handle;
    struct memory *m = s->memory;
    gb_presentation_cancel(s);
    gb_binding_destroy(&s->executor);
    m->used -= s->executor_bytes;
    gb_presentation_snapshot_release(s->current);
    gb_view_snapshot_release(s->input);
    if (s->providers) {
        for (uint64_t i = 0; i < s->program->providers; ++i)
            blob_release(m, s->providers[i]);
        release(m, s->providers, (size_t)s->program->providers * sizeof(*s->providers));
    }
    clear_staged_providers(s);
    if (s->staged_providers)
        release(m, s->staged_providers,
                (size_t)s->program->providers * sizeof(*s->staged_providers));
    if (s->provider_binding)
        release(m, s->provider_binding, (size_t)s->program->providers);
    if (s->static_images) {
        for (uint64_t i = 0; i < s->program->images; ++i)
            gb_pixel_asset_release(s->static_images[i]);
        release(m, s->static_images, (size_t)s->program->images * sizeof(*s->static_images));
    }
    if (s->scrolls)
        release(m, s->scrolls, (size_t)s->program->scrollables * sizeof(*s->scrolls));
    if (s->follower_targets)
        release(m, s->follower_targets,
                (size_t)s->program->follower_count * sizeof(*s->follower_targets));
    release(m, s->sources, (size_t)s->program->max_sources * sizeof(*s->sources));
    release(m, s->marked, (size_t)(s->program->contents / 8 + (s->program->contents % 8 != 0)));
    release(m, s->queue, s->queue_capacity * sizeof(*s->queue));
    release(m, s->caret_values, (size_t)s->program->anchors * sizeof(*s->caret_values));
    gb_presentation_program_release(s->program);
    release(m, s, sizeof(*s));
    memory_release(m);
    *handle = nullptr;
}
static const struct gb_text_style *font_at(const void *owner, uint64_t index)
{
    const struct gb_presentation_snapshot *snapshot = owner;
    return index < snapshot->program->profile_count ? snapshot->program->profiles[index].font
                                                    : nullptr;
}
uint64_t gb_presentation_pixel_count(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? snapshot->program->images : 0;
}
int gb_presentation_pixel(const struct gb_presentation_snapshot *snapshot, uint64_t index,
                          struct gb_image_run *out)
{
    if (!snapshot || !out || index >= snapshot->program->images)
        return -EINVAL;
    const struct gb_presentation_program *p = snapshot->program;
    uint64_t content = index_at(p->image_contents, index, p->wide);
    const struct gb_decl_node *definition =
        gb_declarations_node(gb_view_program_declarations(p->view),
                             gb_view_node_definition(&p->nodes[p->content_views[content]]));
    struct gb_pixel_asset *asset = value_at(snapshot, content);
    uint32_t rep = (definition->flags & GB_NODE_CONTENT_PLAN) ? definition->image.representation
                                                              : GB_PIXEL_AUTO;
    *out = (struct gb_image_run){asset, asset ? rep : 0};
    return 0;
}
static void resolve_box_visual(const struct gb_presentation_snapshot *snapshot, uint64_t view,
                               const struct profile *prof, uint32_t *out_bg,
                               const struct gb_visual_style **out_vis)
{
    const struct gb_presentation_program *p = snapshot->program;
    uint32_t bg = prof->background;
    const struct gb_visual_style *vis = &prof->visual;
    if (prof->state_flags && prof->variant_index < p->variant_count &&
        (snapshot->hovered_view != UINT64_MAX || snapshot->active_view != UINT64_MAX)) {
        bool is_h = false, is_a = false;
        if (prof->state_flags & STATE_HAS_HOVER)
            is_h = view_contains(p, view, snapshot->hovered_view);
        else {
            if (prof->state_flags & STATE_INH_HOVER_FG)
                is_h |= view_contains(p, view_walk_up(p, view, prof->hover_fg_hops),
                                      snapshot->hovered_view);
            if (prof->state_flags & STATE_INH_HOVER_MARQUEE)
                is_h |= view_contains(p, view_walk_up(p, view, prof->hover_mq_hops),
                                      snapshot->hovered_view);
        }
        if (prof->state_flags & STATE_HAS_ACTIVE)
            is_a = view_contains(p, view, snapshot->active_view);
        else {
            if (prof->state_flags & STATE_INH_ACTIVE_FG)
                is_a |= view_contains(p, view_walk_up(p, view, prof->active_fg_hops),
                                      snapshot->active_view);
            if (prof->state_flags & STATE_INH_ACTIVE_MARQUEE)
                is_a |= view_contains(p, view_walk_up(p, view, prof->active_mq_hops),
                                      snapshot->active_view);
        }
        if (is_h || is_a) {
            const struct state_variants *var = &p->variants[prof->variant_index];
            const struct visual_override *ovr = (is_h && is_a) ? &var->hover_active
                                                : is_a         ? &var->active
                                                               : &var->hover;
            bg = ovr->background;
            vis = &ovr->visual;
        }
    }
    *out_bg = bg;
    *out_vis = vis;
}
static int image_item(const void *owner, uint64_t node, uint64_t view,
                      struct gb_scene_image_item *out)
{
    const struct gb_presentation_snapshot *snapshot = owner;
    const struct gb_presentation_program *p = snapshot->program;
    if (!out || node >= p->input.count)
        return -EINVAL;
    uint64_t index = index_at(p->node_data, node, p->wide);
    *out = (struct gb_scene_image_item){0};
    uint8_t kind = p->input.kinds[node] & GB_LAYOUT_KIND_MASK;
    if (kind == GB_VIEW_TEXT) {
        if (index >= p->contents || p->content_views[index] != view)
            return -EPROTO;
        out->identity = p->nodes[view].identity;
        out->font = index_at(p->content_profiles, index, p->wide);
        uint32_t definition = gb_view_node_definition(&p->nodes[view]);
        int r = gb_declarations_text_literal(gb_view_program_declarations(p->view), definition,
                                             &out->text);
        if (r == -ENODATA) {
            struct gb_text_snapshot *text = value_at(snapshot, index);
            if (!text)
                return -EPROTO;
            out->text = gb_text_snapshot_bytes(text);
        } else if (r)
            return r;
        index = out->font;
    } else if (kind == GB_VIEW_IMAGE) {
        struct gb_image_run run;
        int r = gb_presentation_pixel(snapshot, index, &run);
        if (r)
            return r;
        if (run.asset)
            out->pixels = (struct gb_scene_pixel_reference){index + 1, run.representation};
        uint64_t content = index_at(p->image_contents, index, p->wide);
        if (p->content_views[content] != view)
            return -EPROTO;
        index = index_at(p->content_profiles, content, p->wide);
    } else if (kind == GB_VIEW_PROVIDER) {
        out->identity = p->nodes[view].identity;
        const struct provider_blob *blob =
            snapshot->providers ? snapshot->providers[index] : nullptr;
        if (blob)
            out->provider_subtree = (struct gb_bytes){blob->data, blob->length};
        index = p->provider_meta[index].profile;
    }
    const struct profile *prof = &p->profiles[index];
    uint32_t bg = 0;
    const struct gb_visual_style *vis = nullptr;
    resolve_box_visual(snapshot, view, prof, &bg, &vis);
    out->background = bg;
    if (!gb_visual_style_is_plain(vis))
        out->visual = vis;
    out->semantic = (struct gb_semantic_node){.node = node,
                                              .role = prof->role,
                                              .accessibility_id = prof->accessibility_id,
                                              .label = prof->label};
    return 0;
}
static const struct gb_box_style *snapshot_box_at(const void *owner, uint64_t index)
{
    const struct gb_presentation_snapshot *snapshot = owner;
    const struct gb_presentation_program *p = snapshot->program;
    if (index < p->box_count)
        return p->boxes[index];
    uint64_t sc = index - p->box_count;
    return sc < p->scrollables && snapshot->scroll_boxes ? &snapshot->scroll_boxes[sc].style
                                                         : nullptr;
}
static void snapshot_layout_acquire(void *owner)
{
    gb_presentation_snapshot_acquire(owner);
}
static void snapshot_layout_release(void *owner)
{
    gb_presentation_snapshot_release(owner);
}
int gb_presentation_set_scroll(struct gb_presentation_state *s, uint64_t view_node, double scroll_x,
                               double scroll_y)
{
    if (!s || !isfinite(scroll_x) || !isfinite(scroll_y))
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    scroll_x = fmax(0.0, scroll_x);
    scroll_y = fmax(0.0, scroll_y);
    const struct gb_presentation_program *p = s->program;
    bool found = false, changed = false;
    for (uint64_t i = 0; i < p->scrollables; ++i) {
        if (p->scroll_views[i] == view_node) {
            found = true;
            if (s->scrolls[i].x != scroll_x || s->scrolls[i].y != scroll_y) {
                s->scrolls[i] = (struct scroll_override){scroll_x, scroll_y};
                changed = true;
            }
        }
    }
    if (!found)
        return -ENOENT;
    if (changed)
        s->external_dirty = true;
    return 0;
}
int gb_presentation_get_scroll(const struct gb_presentation_snapshot *snapshot, uint64_t view_node,
                               double *scroll_x, double *scroll_y)
{
    if (!snapshot)
        return -EINVAL;
    const struct gb_presentation_program *p = snapshot->program;
    for (uint64_t i = 0; i < p->scrollables; ++i) {
        if (p->scroll_views[i] == view_node) {
            const struct gb_box_ext *ext =
                snapshot->scroll_boxes
                    ? &snapshot->scroll_boxes[i].ext
                    : gb_box_style_ext(box_at(
                          p, index_at(p->input.profiles, p->scroll_nodes[i], p->input.wide)));
            if (scroll_x)
                *scroll_x = ext->scroll[0];
            if (scroll_y)
                *scroll_y = ext->scroll[1];
            return 0;
        }
    }
    return -ENOENT;
}
/* Box construction preserves view order. Follower metadata is its ordered subsequence. */
static uint64_t follower_slot(const struct gb_presentation_program *p, uint64_t view)
{
    if (p->follower_groups) {
        uint64_t number = view >> 6;
        if (number >= p->follower_groups)
            return UINT64_MAX;
        const struct follower_group *group = &follower_groups(p)[number];
        uint64_t bits;
        memcpy(&bits, group->bits, sizeof(bits));
        uint64_t bit = UINT64_C(1) << (view & 63);
        return bits & bit ? (uint64_t)group->first + stdc_count_ones(bits & (bit - 1)) : UINT64_MAX;
    }
    if (p->follower_count <= 1)
        return p->follower_count && follower_at(p, 0).view_node == view ? 0 : UINT64_MAX;
    uint64_t lo = 0, hi = p->follower_count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (follower_at(p, mid).view_node < view)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < p->follower_count && follower_at(p, lo).view_node == view ? lo : UINT64_MAX;
}

int gb_presentation_set_follower_target(struct gb_presentation_state *s, uint64_t follower_view,
                                        uint64_t target_view)
{
    if (!s)
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    const struct gb_presentation_program *p = s->program;
    uint64_t slot = follower_slot(p, follower_view);
    if (slot == UINT64_MAX)
        return -ENOENT;
    uint64_t resolved = UINT64_MAX;
    if (target_view != UINT64_MAX) {
        uint64_t vcount =
            gb_view_topology_count(gb_style_sheet_topology(gb_box_tree_styles(p->tree)));
        if (target_view >= vcount)
            return -ENOENT;
        uint64_t tbox = gb_box_tree_owner(p->tree, target_view);
        if (tbox >= p->input.count || tbox == follower_at(p, slot).box_node)
            return -ENOENT;
        resolved = index_at(p->input.sources, tbox, p->input.wide);
    }
    if (s->follower_targets[slot] == resolved)
        return 0;
    s->follower_targets[slot] = resolved;
    s->external_dirty = true;
    return 1;
}
int gb_presentation_get_follower_target(const struct gb_presentation_snapshot *snapshot,
                                        uint64_t follower_view, uint64_t *out_target_view)
{
    if (!snapshot || !out_target_view)
        return -EINVAL;
    const struct gb_presentation_program *p = snapshot->program;
    uint64_t slot = follower_slot(p, follower_view);
    if (slot == UINT64_MAX)
        return -ENOENT;
    *out_target_view = resolve_follower_target(snapshot, slot);
    return 0;
}
int gb_presentation_set_pointer_state(struct gb_presentation_state *s, uint64_t hovered_identity,
                                      uint64_t active_identity)
{
    if (!s)
        return -EINVAL;
    if (s->phase != IDLE)
        return -EBUSY;
    const struct gb_presentation_program *p = s->program;
    s->hovered_id = hovered_identity;
    s->active_id = active_identity;
    if (!p->has_pointer_states && !p->follower_count) {
        s->hovered_view = UINT64_MAX;
        s->active_view = UINT64_MAX;
        return 0;
    }
    uint64_t old_h = s->hovered_view, old_a = s->active_view;
    uint64_t new_h =
        p->has_pointer_states ? find_view_by_identity(p, hovered_identity) : UINT64_MAX;
    uint64_t new_a = find_view_by_identity(p, active_identity);
    s->hovered_view = new_h;
    s->active_view = new_a;
    if (old_h == new_h && old_a == new_a)
        return 0;
    bool changed = false;
    if (p->has_pointer_states)
        changed = chain_changed(p, old_h, old_h, old_a, new_h, new_a) ||
                  chain_changed(p, new_h, old_h, old_a, new_h, new_a) ||
                  chain_changed(p, old_a, old_h, old_a, new_h, new_a) ||
                  chain_changed(p, new_a, old_h, old_a, new_h, new_a);
    if (!changed && p->follower_count && old_a != new_a) {
        for (uint64_t f = 0; f < p->follower_count; ++f) {
            if (s->follower_targets && s->follower_targets[f] != UINT64_MAX)
                continue;
            if (follower_active_sibling(p, f, old_a) != follower_active_sibling(p, f, new_a)) {
                changed = true;
                break;
            }
        }
    }
    if (!changed)
        return 0;
    s->external_dirty = true;
    return 1;
}
static bool same_provider_blob(const struct provider_blob *a, const struct provider_blob *b)
{
    if (a == b)
        return true;
    if (!a || !b || a->length != b->length)
        return false;
    return !a->length || !memcmp(a->data, b->data, a->length);
}
bool gb_presentation_patch_eligible(const struct gb_presentation_snapshot *old_snapshot,
                                    const struct gb_presentation_snapshot *new_snapshot)
{
    if (!old_snapshot || !new_snapshot || old_snapshot->program != new_snapshot->program)
        return false;
    if (!old_snapshot->revision || new_snapshot->revision <= old_snapshot->revision)
        return false;
    const struct gb_presentation_program *p = old_snapshot->program;
    for (uint64_t i = 0; i < p->images; ++i) {
        uint64_t c = index_at(p->image_contents, i, p->wide);
        if (value_at(old_snapshot, c) != value_at(new_snapshot, c))
            return false;
    }
    for (uint64_t i = 0; i < p->providers; ++i) {
        const struct provider_blob *oa =
            old_snapshot->providers ? old_snapshot->providers[i] : nullptr;
        const struct provider_blob *na =
            new_snapshot->providers ? new_snapshot->providers[i] : nullptr;
        if (!same_provider_blob(oa, na))
            return false;
    }
    return true;
}
static int append_patch_op(uint8_t *out, uint32_t capacity, uint32_t *offset, uint32_t *op_count,
                           const struct gb_render_patch_op *op)
{
    if (*op_count == UINT32_MAX)
        return -EOVERFLOW;
    uint32_t written = 0;
    int r = gb_render_patch_op_write(out + *offset, capacity - *offset, op, &written);
    if (r)
        return r;
    if (ckd_add(offset, *offset, written))
        return -EOVERFLOW;
    ++*op_count;
    return 0;
}
int gb_presentation_encode_patch(const struct gb_presentation_snapshot *old_snapshot,
                                 const struct gb_presentation_snapshot *new_snapshot,
                                 uint64_t scene, uint8_t *out, uint32_t capacity,
                                 uint32_t *out_length)
{
    if (out_length)
        *out_length = 0;
    if (!old_snapshot || !new_snapshot || !scene || !out || !out_length)
        return -EINVAL;
    if (!gb_presentation_patch_eligible(old_snapshot, new_snapshot))
        return -EXDEV;
    if (capacity < GB_RENDER_PATCH_BYTES)
        return -ENOSPC;
    const struct gb_presentation_program *p = old_snapshot->program;
    uint32_t offset = GB_RENDER_PATCH_BYTES, op_count = 0;

    /* 1. Text leaves: O(changed) via copy-on-write 64-leaf content blocks. */
    size_t nblocks = directories(p);
    for (size_t bi = 0; bi < nblocks; ++bi) {
        const struct content_block *ob = old_snapshot->blocks[bi];
        const struct content_block *nb = new_snapshot->blocks[bi];
        if (ob == nb)
            continue;
        size_t count = block_count(p, bi);
        for (size_t k = 0; k < count; ++k) {
            void *ov = ob ? ob->values[k] : nullptr;
            void *nv = nb ? nb->values[k] : nullptr;
            if (ov == nv)
                continue;
            uint64_t c = (uint64_t)bi * CHUNK + k;
            if (image_content(p, c))
                return -EXDEV;
            if (!nv)
                return -EPROTO;
            struct gb_bytes nt = gb_text_snapshot_bytes(nv);
            if (ov) {
                struct gb_bytes ot = gb_text_snapshot_bytes(ov);
                if (ot.length == nt.length && (!nt.length || !memcmp(ot.data, nt.data, nt.length)))
                    continue;
            }
            if (nt.length && gb_utf8_portable_prefix(nt.data, nt.length) != nt.length)
                return -EILSEQ;
            uint64_t view = p->content_views[c];
            uint64_t box = gb_box_tree_owner(p->tree, view);
            if (box >= p->input.count ||
                (p->input.kinds[box] & GB_LAYOUT_KIND_MASK) != GB_VIEW_TEXT)
                return -EPROTO;
            struct gb_render_patch_op op = {
                .node = box, .kind = GB_PATCH_TEXT, .param = nt.length, .text = nt};
            int r = append_patch_op(out, capacity, &offset, &op_count, &op);
            if (r)
                return r;
        }
    }

    /* 2. Visual overrides (:hover / :active transitions). */
    if (p->stateful_count && (old_snapshot->hovered_view != new_snapshot->hovered_view ||
                              old_snapshot->active_view != new_snapshot->active_view)) {
        for (uint64_t si = 0; si < p->stateful_count; ++si) {
            uint64_t box = index_at(p->stateful_boxes, si, p->input.wide);
            uint64_t view = index_at(p->input.sources, box, p->input.wide);
            const struct profile *prof = &p->profiles[box_profile_index(p, box)];
            uint32_t old_bg = 0, new_bg = 0;
            const struct gb_visual_style *old_raw = nullptr, *new_raw = nullptr;
            resolve_box_visual(old_snapshot, view, prof, &old_bg, &old_raw);
            resolve_box_visual(new_snapshot, view, prof, &new_bg, &new_raw);
            bool old_plain = gb_visual_style_is_plain(old_raw);
            bool new_plain = gb_visual_style_is_plain(new_raw);
            bool same_vis = (old_plain && new_plain) ||
                            (!old_plain && !new_plain &&
                             (old_raw == new_raw || !memcmp(old_raw, new_raw, sizeof(*old_raw))));
            if (old_bg == new_bg && same_vis)
                continue;
            struct gb_render_patch_op op = {.node = box, .param = new_bg};
            if (!new_plain || !gb_visual_style_is_plain(&prof->visual)) {
                if (gb_visual_style_validate(new_raw))
                    return -EINVAL;
                op.kind = GB_PATCH_VISUAL;
                op.visual =
                    (struct gb_bytes){(const uint8_t *)new_raw, GB_RENDER_PATCH_VISUAL_BYTES};
            } else {
                op.kind = GB_PATCH_BG;
                op.flags = !old_plain ? GB_PATCH_BG_CLEAR_VISUAL : 0;
            }
            int r = append_patch_op(out, capacity, &offset, &op_count, &op);
            if (r)
                return r;
        }
    }

    /* 3. Scrollable box offset deltas. */
    for (uint64_t i = 0; i < p->scrollables; ++i) {
        const struct gb_box_ext *base_ext = gb_box_style_ext(
            box_at(p, index_at(p->input.profiles, p->scroll_nodes[i], p->input.wide)));
        double ox = old_snapshot->scroll_boxes ? old_snapshot->scroll_boxes[i].ext.scroll[0]
                                               : base_ext->scroll[0];
        double oy = old_snapshot->scroll_boxes ? old_snapshot->scroll_boxes[i].ext.scroll[1]
                                               : base_ext->scroll[1];
        double nx = new_snapshot->scroll_boxes ? new_snapshot->scroll_boxes[i].ext.scroll[0]
                                               : base_ext->scroll[0];
        double ny = new_snapshot->scroll_boxes ? new_snapshot->scroll_boxes[i].ext.scroll[1]
                                               : base_ext->scroll[1];
        if (ox == nx && oy == ny)
            continue;
        if (nx == 0.0)
            nx = 0.0;
        if (ny == 0.0)
            ny = 0.0;
        struct gb_render_patch_op op = {
            .node = p->scroll_nodes[i], .kind = GB_PATCH_SCROLL, .scroll = {nx, ny}};
        int r = append_patch_op(out, capacity, &offset, &op_count, &op);
        if (r)
            return r;
    }

    /* 4. Subpixel follower target deltas. */
    for (uint64_t f = 0; f < p->follower_count; ++f) {
        uint64_t old_t = resolve_follower_target(old_snapshot, f);
        uint64_t new_t = resolve_follower_target(new_snapshot, f);
        if (old_t == new_t)
            continue;
        const struct follower_meta meta = follower_at(p, f);
        struct gb_render_patch_op op = {
            .node = meta.box_node,
            .kind = GB_PATCH_FOLLOWER,
            .follower = {.target_box =
                             new_t == UINT64_MAX ? UINT64_MAX : gb_box_tree_owner(p->tree, new_t),
                         .tau_usec = meta.tau_usec}};
        int r = append_patch_op(out, capacity, &offset, &op_count, &op);
        if (r)
            return r;
    }

    struct gb_render_patch_header hdr = {.scene = scene,
                                         .revision = new_snapshot->revision,
                                         .base_revision = old_snapshot->revision,
                                         .total_length = offset,
                                         .op_count = op_count,
                                         .flags = 0};
    int hr = gb_render_patch_header_write(out, &hdr);
    if (hr)
        return hr;
    *out_length = offset;
    return 0;
}
uint64_t gb_presentation_source_identity(const struct gb_presentation_snapshot *snapshot,
                                         uint64_t source)
{
    return source < gb_presentation_source_count(snapshot)
               ? snapshot->program->nodes[source].identity
               : 0;
}

uint64_t gb_presentation_find_view(const struct gb_presentation_snapshot *snapshot,
                                   uint64_t identity)
{
    return snapshot ? find_view_by_identity(snapshot->program, identity) : UINT64_MAX;
}
uint64_t gb_presentation_semantic_count(const struct gb_presentation_snapshot *snapshot)
{
    return snapshot ? snapshot->program->semantic_count : 0;
}
int gb_presentation_snapshot_extract_semantics(const struct gb_presentation_snapshot *snapshot,
                                               struct gb_semantic_node *out, uint64_t capacity,
                                               uint64_t *out_count)
{
    if (out_count)
        *out_count = 0;
    if (!snapshot)
        return -EINVAL;
    const struct gb_presentation_program *p = snapshot->program;
    uint64_t total = p->semantic_count;
    if (out_count)
        *out_count = total;
    if (!total)
        return 0;
    if (!out)
        return -EINVAL;
    if (capacity < total)
        return -ENOSPC;
    uint64_t written = 0;
    for (uint64_t i = 0; i < p->input.count; ++i) {
        const struct profile *prof = &p->profiles[box_profile_index(p, i)];
        if (!profile_has_semantic(prof))
            continue;
        if (written >= total)
            return -EPROTO;
        out[written++] = (struct gb_semantic_node){
            .node = i,
            .role = prof->role,
            .accessibility_id = {prof->accessibility_id.length ? prof->accessibility_id.data
                                                               : nullptr,
                                 prof->accessibility_id.length},
            .label = {prof->label.length ? prof->label.data : nullptr, prof->label.length}};
    }
    if (written != total)
        return -EPROTO;
    return 0;
}
static int image_follower(const void *owner, uint32_t ordinal, struct gb_scene_follower *out)
{
    const struct gb_presentation_snapshot *snapshot = owner;
    const struct gb_presentation_program *p = snapshot->program;
    if (ordinal >= p->follower_count)
        return -EPROTO;
    const struct follower_meta f = follower_at(p, ordinal);
    uint64_t target = resolve_follower_target(snapshot, ordinal);
    *out = (struct gb_scene_follower){
        .box = f.box_node,
        .identity = p->nodes[f.view_node].identity,
        .target = target == UINT64_MAX ? UINT64_MAX : gb_box_tree_owner(p->tree, target)};
    return 0;
}
struct gb_scene_image_source gb_presentation_image_source(struct gb_presentation_snapshot *snapshot)
{
    if (!snapshot)
        return (struct gb_scene_image_source){0};
    struct gb_presentation_program *p = snapshot->program;
    struct gb_layout_input layout = p->input;
    uint64_t boxes = p->box_count;
    if (snapshot->scroll_boxes && p->scrollables) {
        layout.profiles = p->scroll_profiles;
        layout.owner = snapshot;
        layout.style = snapshot_box_at;
        layout.acquire = snapshot_layout_acquire;
        layout.release = snapshot_layout_release;
        boxes += p->scrollables;
    }
    return (struct gb_scene_image_source){.layout = layout,
                                          .boxes = boxes,
                                          .fonts = p->images == p->contents ? 0 : p->profile_count,
                                          .owner = snapshot,
                                          .font = font_at,
                                          .item = image_item,
                                          .follower_owner = snapshot,
                                          .follower = image_follower,
                                          .hit_test = p->interactive};
}
