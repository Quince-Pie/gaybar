#include "export.h"
#include "kdl_space.h"
#include "protocol/configuration_private.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

void gb_config_image_free(struct gb_config_image *image)
{
    if (image) {
        free_sized(image->data, image->length);
        *image = (struct gb_config_image){};
    }
}
int gb_config_project(const struct gb_config *source, uint32_t root, size_t budget,
                      struct gb_config_image *out)
{
    if (!out || out->data || out->length)
        return -EINVAL;
    struct gb_config_selection selected;
    int r = gb_config_select(source, root, &selected);
    if (r < 0)
        return r;
    if (selected.length > budget)
        return -ENOSPC;
    uint8_t *data = malloc(selected.length);
    if (!data)
        return -ENOMEM;
    r = gb_config_write_selection(&selected, data, selected.length);
    if (r < 0) {
        free_sized(data, selected.length);
        return r;
    }
    *out = (struct gb_config_image){data, selected.length};
    return 0;
}

static uint32_t scalar_columns(const uint8_t *bytes, uint32_t from, uint32_t to)
{
    uint32_t columns = 1;
    for (uint32_t i = from; i < to; ++i)
        if ((bytes[i] & 0xc0u) != 0x80u)
            ++columns;
    return columns;
}
int gb_line_index_init(struct gb_line_index *index, struct gb_bytes source, size_t budget)
{
    if (!index || index->lines || (source.length && !source.data))
        return -EINVAL;
    uint32_t count = 1;
    for (uint32_t i = 0; i < source.length;) {
        unsigned n = gb_kdl_newline(source.data + i, source.length - i);
        if (n && ckd_add(&count, count, 1))
            return -EOVERFLOW;
        i += n ? n : 1;
    }
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)count, sizeof(uint32_t)))
        return -EOVERFLOW;
    if (bytes > budget)
        return -ENOSPC;
    uint32_t *lines = malloc(bytes);
    if (!lines)
        return -ENOMEM;
    lines[0] = 0;
    uint32_t at = 1;
    for (uint32_t i = 0; i < source.length;) {
        unsigned n = gb_kdl_newline(source.data + i, source.length - i);
        i += n ? n : 1;
        if (n)
            lines[at++] = i;
    }
    *index = (struct gb_line_index){.source = source, .lines = lines, .count = count};
    return 0;
}
void gb_line_index_destroy(struct gb_line_index *index)
{
    if (index) {
        free_sized(index->lines, (size_t)index->count * sizeof(*index->lines));
        *index = (struct gb_line_index){};
    }
}
static struct gb_source_point locate_indexed(const struct gb_line_index *index, uint32_t offset)
{
    uint32_t clamped = offset > index->source.length ? index->source.length : offset;
    uint32_t lo = 0, hi = index->count;
    while (lo + 1 < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (index->lines[mid] <= clamped)
            lo = mid;
        else
            hi = mid;
    }
    uint32_t col =
        index->source.data ? scalar_columns(index->source.data, index->lines[lo], clamped) : 1;
    return (struct gb_source_point){
        .offset = clamped, .line = lo + 1, .column = col, .line_start = index->lines[lo]};
}
int gb_line_index_locate(const struct gb_line_index *index, uint32_t start, uint32_t end,
                         struct gb_source_span *out)
{
    if (!index || !index->lines || !index->count || !out)
        return -EINVAL;
    if (end < start)
        end = start;
    *out = (struct gb_source_span){.start = locate_indexed(index, start),
                                   .end = locate_indexed(index, end)};
    return 0;
}
int gb_source_locate(struct gb_bytes source, uint32_t start, uint32_t end,
                     struct gb_source_span *out)
{
    if (!out || (source.length && !source.data))
        return -EINVAL;
    if (end < start)
        end = start;
    uint32_t s = start > source.length ? source.length : start;
    uint32_t e = end > source.length ? source.length : end;
    uint32_t line = 1, line_start = 0, cursor = 0;
    struct gb_source_span points = {};
    for (unsigned k = 0; k < 2; ++k) {
        uint32_t pos = k ? e : s;
        while (cursor < pos) {
            unsigned n = gb_kdl_newline(source.data + cursor, source.length - cursor);
            if (n > pos - cursor)
                break;
            cursor += n ? n : 1;
            if (n) {
                if (ckd_add(&line, line, 1))
                    return -EOVERFLOW;
                line_start = cursor;
            }
        }
        struct gb_source_point point = {
            .offset = pos,
            .line = line,
            .line_start = line_start,
            .column = source.data ? scalar_columns(source.data, line_start, pos) : 1};
        if (k)
            points.end = point;
        else
            points.start = point;
    }
    *out = points;
    return 0;
}

static const char *const win_names[GB_WIN_COUNT] = {"view",
                                                    "edge",
                                                    "layer",
                                                    "keyboard",
                                                    "width",
                                                    "height",
                                                    "exclusive_zone",
                                                    "margin",
                                                    "visible",
                                                    "color_policy",
                                                    "scale",
                                                    "ui_scale",
                                                    "render_node",
                                                    "sample_node",
                                                    "configure_timeout",
                                                    "autohide.enabled",
                                                    "autohide.reveal_delay",
                                                    "autohide.hide_delay",
                                                    "exclusive_edge",
                                                    "input_region",
                                                    "migration",
                                                    "glass"};
static const char *const autohide_keys[3] = {"enabled", "reveal_delay", "hide_delay"};
static const char *const match_keys[4] = {"name", "description", "make", "model"};

const char *gb_win_field_name(uint32_t slot)
{
    return slot < GB_WIN_COUNT ? win_names[slot] : nullptr;
}
const char *gb_specificity_name(enum gb_rule_specificity specificity)
{
    switch (specificity) {
    case GB_RULE_UNIVERSAL:
        return "universal";
    case GB_RULE_PATTERN:
        return "pattern";
    case GB_RULE_EXACT:
        return "exact";
    }
    return "unknown";
}
static struct gb_bytes cstr_bytes(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}
int gb_output_rule_selector(const struct gb_declarations *d, uint32_t rule_id,
                            struct gb_rule_selector *out)
{
    if (!d || !out || rule_id >= gb_declarations_output_count(d))
        return -EINVAL;
    const struct gb_decl_output *rule = gb_declarations_output(d, rule_id);
    const struct gb_config *input = gb_declarations_input(d);
    struct gb_config_value table;
    int r = gb_config_get(input, rule->source, &table);
    if (r < 0)
        return r;
    struct gb_rule_selector sel = {.rule = rule_id,
                                   .rule_start = table.start,
                                   .rule_end = table.end,
                                   .specificity = (enum gb_rule_specificity)rule->specificity};
    uint32_t match_id = GB_CONFIG_NONE;
    r = gb_config_find(input, rule->source, GB_BYTES_LITERAL("match"), &match_id);
    if (r == 0) {
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t field_id = GB_CONFIG_NONE;
            int found = gb_config_find(input, match_id, cstr_bytes(match_keys[i]), &field_id);
            if (found == 0) {
                struct gb_config_value v;
                if ((r = gb_config_get(input, field_id, &v)) < 0)
                    return r;
                if (v.kind == GB_CONFIG_STRING)
                    sel.patterns[i] = v.text;
            } else if (found != -ENOENT)
                return found;
        }
        if (!sel.patterns[0].length) {
            uint32_t alias_id = GB_CONFIG_NONE;
            if (gb_config_find(input, match_id, GB_BYTES_LITERAL("alias"), &alias_id) == 0) {
                struct gb_config_value v;
                if (!gb_config_get(input, alias_id, &v) && v.kind == GB_CONFIG_STRING)
                    sel.patterns[0] = v.text;
            }
        }
    } else if (r != -ENOENT)
        return r;
    if (!sel.patterns[0].length) {
        uint32_t alias_id = GB_CONFIG_NONE;
        if (gb_config_find(input, rule->source, GB_BYTES_LITERAL("alias"), &alias_id) == 0) {
            struct gb_config_value v;
            if (!gb_config_get(input, alias_id, &v) && v.kind == GB_CONFIG_STRING)
                sel.patterns[0] = v.text;
        }
    }
    *out = sel;
    return 0;
}
int gb_output_winner_inspect(const struct gb_output_effective *effective, uint32_t slot,
                             struct gb_output_winner *out)
{
    if (!effective || !effective->owner || !out || slot >= GB_WIN_COUNT)
        return -EINVAL;
    uint32_t rule_id = effective->winners[slot];
    struct gb_output_winner w = {
        .field = win_names[slot], .slot = slot, .rule = {.rule = GB_SCHEMA_NONE}};
    if (rule_id == GB_SCHEMA_NONE) {
        *out = w;
        return 0;
    }
    const struct gb_declarations *d = effective->owner;
    int r = gb_output_rule_selector(d, rule_id, &w.rule);
    if (r < 0)
        return r;
    const struct gb_decl_output *rule = gb_declarations_output(d, rule_id);
    const struct gb_config *input = gb_declarations_input(d);
    bool is_autohide = slot >= GB_WIN_AUTOHIDE && slot <= GB_WIN_HIDE_DELAY;
    uint32_t parent = is_autohide ? rule->autohide : rule->source;
    const char *key = is_autohide ? autohide_keys[slot - GB_WIN_AUTOHIDE] : win_names[slot];
    uint32_t field_id = GB_CONFIG_NONE;
    r = gb_config_find(input, parent, cstr_bytes(key), &field_id);
    if (r < 0)
        return r;
    struct gb_config_value field_val;
    r = gb_config_get(input, field_id, &field_val);
    if (r < 0)
        return r;
    w.from_rule = true;
    w.field_start = field_val.start;
    w.field_end = field_val.end;
    *out = w;
    return 0;
}
int gb_output_style_inspect(const struct gb_output_effective *effective, uint32_t index,
                            struct gb_style_layer_info *out)
{
    if (!effective || !effective->owner || !out || index >= effective->style_count)
        return -EINVAL;
    const struct gb_declarations *d = effective->owner;
    const struct gb_config *input = gb_declarations_input(d);
    struct gb_style_declaration s = effective->styles[index];
    struct gb_config_value v;
    int r = gb_config_get(input, s.source, &v);
    if (r < 0)
        return r;
    struct gb_style_layer_info info = {.is_theme = s.rule == GB_SCHEMA_NONE,
                                       .source_node = s.source,
                                       .start = v.start,
                                       .end = v.end,
                                       .rule = {.rule = GB_SCHEMA_NONE}};
    if (!info.is_theme && (r = gb_output_rule_selector(d, s.rule, &info.rule)) < 0)
        return r;
    *out = info;
    return 0;
}
