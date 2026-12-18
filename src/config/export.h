#ifndef GAYBAR_CONFIG_EXPORT_H
#define GAYBAR_CONFIG_EXPORT_H
#include "image.h"
#include "schema.h"
struct gb_source_point {
    uint32_t offset, line, column, line_start; /* 1-based line and UTF-8 scalar column. */
};
struct gb_source_span {
    struct gb_source_point start, end;
};
struct gb_line_index {
    struct gb_bytes source;
    uint32_t *lines; /* Byte offset of each line start; lines[0] == 0. */
    uint32_t count;
};

[[nodiscard]] int gb_line_index_init(struct gb_line_index *index, struct gb_bytes source,
                                     size_t budget);
void gb_line_index_destroy(struct gb_line_index *index);
[[nodiscard]] int gb_line_index_locate(const struct gb_line_index *index, uint32_t start,
                                       uint32_t end, struct gb_source_span *out);
[[nodiscard]] int gb_source_locate(struct gb_bytes source, uint32_t start, uint32_t end,
                                   struct gb_source_span *out);

enum gb_rule_specificity : uint8_t {
    GB_RULE_UNIVERSAL = 0,
    GB_RULE_PATTERN = 1,
    GB_RULE_EXACT = 2
};
struct gb_rule_selector {
    struct gb_bytes patterns[4]; /* name, description, make, model; data == nullptr if unset. */
    uint32_t rule, rule_start, rule_end;
    enum gb_rule_specificity specificity;
};
struct gb_output_winner {
    const char *field;
    uint32_t slot;
    bool from_rule;
    uint32_t field_start, field_end;
    struct gb_rule_selector rule;
};
struct gb_style_layer_info {
    bool is_theme;
    uint32_t source_node, start, end;
    struct gb_rule_selector rule;
};

const char *gb_win_field_name(uint32_t slot);
const char *gb_specificity_name(enum gb_rule_specificity specificity);
[[nodiscard]] int gb_output_rule_selector(const struct gb_declarations *declarations,
                                          uint32_t rule_id, struct gb_rule_selector *out);
[[nodiscard]] int gb_output_winner_inspect(const struct gb_output_effective *effective,
                                           uint32_t slot, struct gb_output_winner *out);
[[nodiscard]] int gb_output_style_inspect(const struct gb_output_effective *effective,
                                          uint32_t index, struct gb_style_layer_info *out);
#endif
