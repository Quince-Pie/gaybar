/* Implementation fragment of schema.c: shares the declaration allocator and
 * field/origin checks. No standalone entry point or repeated schema pass. */
#include <freebsd/tree.h>

struct binding_key {
    RB_ENTRY(binding_key) link;
    struct gb_bytes text; /* Borrowed GBC bytes, stable while the arena grows. */
    uint64_t row;
    uint32_t owner, id;
    uint8_t current;
};
RB_HEAD(binding_index, binding_key);
struct binding_page {
    struct binding_page *next;
    uint32_t used;
    struct binding_key keys[32];
};
struct binding_builder {
    struct gb_declarations *d;
    struct binding_index sources, cells;
    struct binding_page *pages;
    struct gb_decl_plan plan;
    struct gb_decl_origin literal_origin;
    uint32_t literal_start, literal_length;
};
static int binding_key_compare(const struct binding_key *a, const struct binding_key *b)
{
    if (a->owner != b->owner)
        return (a->owner > b->owner) - (a->owner < b->owner);
    if (a->current != b->current)
        return (a->current > b->current) - (a->current < b->current);
    if (a->row != b->row)
        return (a->row > b->row) - (a->row < b->row);
    uint32_t n = a->text.length < b->text.length ? a->text.length : b->text.length;
    int r = n ? memcmp(a->text.data, b->text.data, n) : 0;
    return r ? r : (a->text.length > b->text.length) - (a->text.length < b->text.length);
}
RB_GENERATE_STATIC(binding_index, binding_key, link, binding_key_compare)
static int binding_index_add(struct binding_builder *b, struct binding_index *index,
                             struct binding_key key)
{
    if (!b->pages || b->pages->used == 32) {
        struct binding_page *p = nullptr;
        int r = reserve(b->d, (void **)&p, 0, sizeof(*p));
        if (r < 0)
            return r;
        *p = (struct binding_page){.next = b->pages};
        b->pages = p;
    }
    struct binding_key *entry = &b->pages->keys[b->pages->used++];
    *entry = key;
    if (RB_INSERT(binding_index, index, entry))
        abort();
    return 0;
}
static int binding_string(struct gb_declarations *d, struct gb_bytes text, uint32_t *offset)
{
    struct gb_decl_bindings *p = &d->bindings;
    uint32_t end;
    if (ckd_add(&end, p->string_count, text.length))
        return -EOVERFLOW;
    int r = grow(d, (void **)&p->strings, &p->string_capacity, end, 1);
    if (r < 0)
        return r;
    *offset = p->string_count;
    if (text.length)
        memcpy(p->strings + p->string_count, text.data, text.length);
    p->string_count = end;
    return 0;
}
static int binding_literal(struct binding_builder *b, struct gb_bytes text,
                           struct gb_decl_origin origin)
{
    if (!text.length)
        return 0;
    uint32_t at;
    int r = binding_string(b->d, text, &at);
    if (r < 0)
        return r;
    if (!b->literal_length) {
        b->literal_start = at;
        b->literal_origin = origin;
    } else {
        if (at != b->literal_start + b->literal_length || origin.source != b->literal_origin.source)
            abort();
        b->literal_origin.end = origin.end;
    }
    b->literal_length += text.length;
    return 0;
}
static int binding_part(struct binding_builder *b, struct gb_binding_code_part part,
                        struct gb_decl_origin origin)
{
    struct gb_decl_bindings *p = &b->d->bindings;
    if (p->part_count == UINT32_MAX)
        return -EOVERFLOW;
    int r = grow(b->d, (void **)&p->parts, &p->part_capacity, p->part_count + 1, sizeof(*p->parts));
    if (!r)
        r = grow(b->d, (void **)&p->origins, &p->origin_capacity, p->part_count + 1,
                 sizeof(*p->origins));
    if (r < 0)
        return r;
    p->parts[p->part_count] = part;
    p->origins[p->part_count++] = origin;
    ++b->plan.part_count;
    return 0;
}
static int binding_flush_literal(struct binding_builder *b)
{
    if (!b->literal_length)
        return 0;
    int r = binding_part(b,
                         (struct gb_binding_code_part){.format = GB_BIND_LITERAL,
                                                       .text = b->literal_start,
                                                       .text_length = b->literal_length},
                         b->literal_origin);
    if (!r)
        b->literal_length = 0;
    return r;
}
static int binding_model_source(struct binding_builder *b,
                                const struct binding_source_options *source, uint32_t *id)
{
    if (source->provider == GB_SCHEMA_NONE)
        return problem(b->d, GB_SCHEMA_NONE, -EINVAL, "field/stale part requires a model source");
    struct binding_key key = {.owner = source->provider, .text = value(b->d, source->table).text};
    struct binding_key *found = RB_FIND(binding_index, &b->sources, &key);
    if (found) {
        *id = found->id;
        return 0;
    }
    struct gb_decl_bindings *p = &b->d->bindings;
    if (p->source_count == UINT32_MAX)
        return -EOVERFLOW;
    int r = grow(b->d, (void **)&p->sources, &p->source_capacity, p->source_count + 1,
                 sizeof(*p->sources));
    if (r < 0)
        return r;
    p->sources[p->source_count++] = (struct gb_decl_model_source){source->provider, source->table};
    *id = key.id = b->plan.source_count++;
    return binding_index_add(b, &b->sources, key);
}
static int intern_cell(struct binding_builder *b, const struct binding_source_options *source,
                       struct gb_bytes column, uint32_t origin, uint32_t *id)
{
    if (source->provider == GB_SCHEMA_NONE)
        return problem(b->d, origin, -EINVAL, "field requires a model source");
    uint32_t model;
    int r = binding_model_source(b, source, &model);
    if (r < 0)
        return r;
    struct binding_key key = {
        .owner = model, .row = source->row, .current = source->current, .text = column};
    struct binding_key *found = RB_FIND(binding_index, &b->cells, &key);
    if (found) {
        *id = found->id;
        return 0;
    }
    struct gb_decl_bindings *p = &b->d->bindings;
    if (p->cell_count == UINT32_MAX)
        return -EOVERFLOW;
    r = grow(b->d, (void **)&p->cells, &p->cell_capacity, p->cell_count + 1, sizeof(*p->cells));
    if (r < 0)
        return r;
    uint32_t at;
    if ((r = binding_string(b->d, column, &at)) < 0)
        return r;
    p->cells[p->cell_count++] =
        (struct gb_binding_code_cell){.row = source->row,
                                      .source = model,
                                      .column = at,
                                      .column_length = column.length,
                                      .flags = source->current ? GB_BIND_CURRENT_ROW : 0};
    *id = key.id = b->plan.cell_count++;
    if (source->current)
        b->plan.flags |= GB_BIND_CURRENT_ROW;
    return binding_index_add(b, &b->cells, key);
}
static int binding_cell(struct binding_builder *b, const struct binding_source_options *source,
                        struct gb_bytes column, uint32_t origin, uint32_t *id)
{
    if (!column.length || memchr(column.data, 0, column.length))
        return problem(b->d, origin, -EINVAL, "invalid binding column name");
    return intern_cell(b, source, column, origin, id);
}
static int binding_fallback(struct binding_builder *b, uint32_t input,
                            struct gb_binding_code_part *part)
{
    struct gb_decl_bindings *p = &b->d->bindings;
    if (input != GB_SCHEMA_NONE) {
        struct gb_config_value v = value(b->d, input);
        if (v.kind != GB_CONFIG_STRING)
            return problem(b->d, input, -EINVAL, "fallback must be text");
        part->text_length = v.text.length;
        return binding_string(b->d, v.text, &part->text);
    }
    if (p->fallback == GB_SCHEMA_NONE) {
        int r = binding_string(b->d, GB_BYTES_LITERAL("—"), &p->fallback);
        if (r < 0)
            return r;
    }
    part->text = p->fallback;
    part->text_length = 3;
    return 0;
}
static int binding_format_spec(struct gb_declarations *d, uint32_t input, struct gb_bytes spec,
                               enum gb_binding_format *format, uint32_t *precision)
{
    *format = GB_BIND_VALUE;
    *precision = 6;
    if (!spec.length || equal(spec, "value"))
        return 0;
    if (equal(spec, "percent") || equal(spec, "iec")) {
        *format = equal(spec, "iec") ? GB_BIND_IEC : GB_BIND_PERCENT;
        *precision = 1;
        return 0;
    }
    if (spec.data[0] != '.')
        return problem(d, input, -EINVAL, "unknown binding format");
    uint32_t i = 1, digits = 0;
    while (i < spec.length && spec.data[i] >= '0' && spec.data[i] <= '9') {
        if (ckd_mul(&digits, digits, 10) || ckd_add(&digits, digits, spec.data[i] - '0'))
            return problem(d, input, -ERANGE, "precision outside message-size range");
        ++i;
    }
    struct gb_bytes suffix = {spec.data + i, spec.length - i};
    if (i == 1 || (!equal(suffix, "f") && !equal(suffix, "%") && !equal(suffix, "iec")))
        return problem(d, input, -EINVAL, "expected .Nf, .N% or .Niec format");
    *format = equal(suffix, "%")     ? GB_BIND_PERCENT
              : equal(suffix, "iec") ? GB_BIND_IEC
                                     : GB_BIND_VALUE;
    *precision = digits;
    return 0;
}
static int binding_compile_format(struct binding_builder *b, uint32_t input,
                                  const struct binding_source_options *source)
{
    struct gb_config_value v = value(b->d, input);
    if (v.kind != GB_CONFIG_STRING)
        return problem(b->d, input, -EINVAL, "format must be text");
    struct gb_bytes text = v.text;
    uint32_t i = 0;
    while (i < text.length) {
        uint32_t first = i;
        while (i < text.length && text.data[i] != '{' && text.data[i] != '}')
            ++i;
        int r = binding_literal(b, (struct gb_bytes){text.data + first, i - first},
                                (struct gb_decl_origin){input, first, i});
        if (r < 0)
            return r;
        if (i == text.length)
            break;
        first = i;
        if (i + 1 < text.length && text.data[i + 1] == text.data[i]) {
            r = binding_literal(b, (struct gb_bytes){text.data + i, 1},
                                (struct gb_decl_origin){input, i, i + 2});
            if (r < 0)
                return r;
            i += 2;
            continue;
        }
        if (text.data[i++] != '}') {
            uint32_t column = i;
            while (i < text.length && text.data[i] != '}' && text.data[i] != ':' &&
                   text.data[i] != '{')
                ++i;
            if (i == column || i == text.length || text.data[i] == '{')
                return problem(b->d, input, -EINVAL, "invalid or unclosed format field");
            struct gb_bytes name = {text.data + column, i - column}, spec = {};
            if (text.data[i] == ':') {
                uint32_t start = ++i;
                while (i < text.length && text.data[i] != '}' && text.data[i] != '{')
                    ++i;
                if (i == text.length || text.data[i] == '{')
                    return problem(b->d, input, -EINVAL, "unclosed format specification");
                spec = (struct gb_bytes){text.data + start, i - start};
            }
            ++i;
            struct gb_binding_code_part part = {};
            if ((r = binding_flush_literal(b)) < 0 ||
                (r = binding_format_spec(b->d, input, spec, &part.format, &part.precision)) < 0 ||
                (r = binding_cell(b, source, name, input, &part.operand)) < 0 ||
                (r = binding_fallback(b, GB_SCHEMA_NONE, &part)) < 0 ||
                (r = binding_part(b, part, (struct gb_decl_origin){input, first, i})) < 0)
                return r;
        } else
            return problem(b->d, input, -EINVAL, "unescaped closing brace in format");
    }
    return 0;
}
static int binding_compile_parts(struct binding_builder *b, uint32_t input,
                                 const struct binding_source_options *default_source)
{
    struct gb_config_value list = value(b->d, input);
    if (list.kind != GB_CONFIG_ARRAY)
        return problem(b->d, input, -EINVAL, "parts must be an array");
    static const char *const names[] = {"text",      "column",   "stale", "format",
                                        "precision", "fallback", "source"};
    for (uint32_t i = 0; i < list.children.count; ++i) {
        uint32_t item = list.children.first + i;
        int r = fields(b->d, item, names, sizeof(names) / sizeof(*names));
        if (r < 0)
            return r;
        uint32_t literal = member(b->d, item, "text"), column = member(b->d, item, "column"),
                 stale = member(b->d, item, "stale");
        if ((literal != GB_SCHEMA_NONE) + (column != GB_SCHEMA_NONE) + (stale != GB_SCHEMA_NONE) !=
            1)
            return problem(b->d, item, -EINVAL,
                           "part requires exactly one of text, column or stale");
        uint32_t content = literal != GB_SCHEMA_NONE  ? literal
                           : column != GB_SCHEMA_NONE ? column
                                                      : stale;
        struct gb_config_value v = value(b->d, content);
        if (v.kind != GB_CONFIG_STRING)
            return problem(b->d, content, -EINVAL, "part content must be text");
        uint32_t fmt = member(b->d, item, "format"), precision = member(b->d, item, "precision"),
                 fallback = member(b->d, item, "fallback"),
                 selected_source = member(b->d, item, "source");
        if (column == GB_SCHEMA_NONE &&
            (fmt != GB_SCHEMA_NONE || precision != GB_SCHEMA_NONE || fallback != GB_SCHEMA_NONE))
            return problem(b->d, item, -EINVAL, "formatting options require a column part");
        struct gb_decl_origin origin = {input, i, i + 1};
        if (literal != GB_SCHEMA_NONE) {
            if (selected_source != GB_SCHEMA_NONE)
                return problem(b->d, selected_source, -EINVAL, "literal part has no model source");
            if ((r = binding_literal(b, v.text, origin)) < 0)
                return r;
            continue;
        }
        struct binding_source_options source = *default_source;
        if (selected_source != GB_SCHEMA_NONE &&
            (r = source_options(b->d, selected_source, &source)) < 0)
            return r;
        if (source.provider == GB_SCHEMA_NONE)
            return problem(b->d, item, -EINVAL, "field/stale part requires a model source");
        if (stale != GB_SCHEMA_NONE && !v.text.length)
            continue;
        if ((r = binding_flush_literal(b)) < 0)
            return r;
        struct gb_binding_code_part part = {.format = GB_BIND_STALE};
        if (stale != GB_SCHEMA_NONE) {
            part.text_length = v.text.length;
            if ((r = binding_model_source(b, &source, &part.operand)) < 0 ||
                (r = binding_string(b->d, v.text, &part.text)) < 0)
                return r;
        } else {
            struct gb_bytes spec = {};
            if (fmt != GB_SCHEMA_NONE) {
                struct gb_config_value format = value(b->d, fmt);
                if (format.kind != GB_CONFIG_STRING)
                    return problem(b->d, fmt, -EINVAL, "format must be text");
                spec = format.text;
            }
            if ((r = binding_format_spec(b->d, fmt == GB_SCHEMA_NONE ? item : fmt, spec,
                                         &part.format, &part.precision)) < 0)
                return r;
            if (precision != GB_SCHEMA_NONE) {
                uint64_t n;
                if (gb_config_u64(&b->d->input, precision, &n) || n > UINT32_MAX)
                    return problem(b->d, precision, -ERANGE,
                                   "precision outside message-size range");
                part.precision = (uint32_t)n;
            }
            if ((r = binding_cell(b, &source, v.text, content, &part.operand)) < 0 ||
                (r = binding_fallback(b, fallback, &part)) < 0)
                return r;
        }
        if ((r = binding_part(b, part, origin)) < 0)
            return r;
    }
    return 0;
}
static int binding_compile_image(struct gb_declarations *d, struct gb_decl_node *node,
                                 uint32_t source, uint32_t config)
{
    static const char *const names[] = {"column", "representation"};
    if (config == GB_SCHEMA_NONE)
        return problem(d, node->source, -EINVAL, "image source requires config.column");
    int r = fields(d, config, names, 2);
    struct binding_source_options selected;
    if (r || (r = source_options(d, source, &selected)))
        return r;
    uint32_t column = member(d, config, "column"),
             representation = member(d, config, "representation");
    struct gb_bytes name;
    if ((r = string(d, column, false, &name)))
        return r;
    uint64_t index = GB_PIXEL_AUTO;
    if (representation != GB_SCHEMA_NONE) {
        struct gb_config_value v = value(d, representation);
        if (!(v.kind == GB_CONFIG_STRING && equal(v.text, "auto")) &&
            (gb_config_u64(&d->input, representation, &index) || index >= GB_PIXEL_AUTO))
            return problem(d, representation, -ERANGE,
                           "expected auto or a valid representation index");
    }
    struct gb_decl_bindings *p = &d->bindings;
    if (p->source_count == UINT32_MAX || p->cell_count == UINT32_MAX)
        return -EOVERFLOW;
    r = grow(d, (void **)&p->sources, &p->source_capacity, p->source_count + 1,
             sizeof(*p->sources));
    if (!r)
        r = grow(d, (void **)&p->cells, &p->cell_capacity, p->cell_count + 1, sizeof(*p->cells));
    if (r)
        return r;
    /* Arity and local source index are intrinsic to an image binding. The typed
     * configuration already owns the checked column bytes through every capture. */
    node->image.source = p->source_count;
    node->image.cell = p->cell_count;
    node->image.representation = (uint32_t)index;
    p->sources[p->source_count++] =
        (struct gb_decl_model_source){selected.provider, selected.table};
    p->cells[p->cell_count++] =
        (struct gb_binding_code_cell){.row = selected.row,
                                      .column = (uint32_t)(name.data - d->input.image.data),
                                      .column_length = name.length,
                                      .flags = selected.current ? GB_BIND_CURRENT_ROW : 0};
    node->flags |= GB_NODE_CONTENT_PLAN;
    if (selected.current && !(node->flags & GB_NODE_ROW_CONTEXT))
        node->flags |= GB_NODE_REQUIRES_ROW;
    return 0;
}
static int binding_compile_text(struct gb_declarations *d, struct gb_decl_node *node,
                                uint32_t source, uint32_t text, uint32_t format, uint32_t parts,
                                uint32_t caret)
{
    struct binding_source_options selected;
    int r = source_options(d, source, &selected);
    if (r < 0)
        return r;
    struct gb_decl_bindings *p = &d->bindings;
    struct binding_builder b = {.d = d,
                                .plan = {.first_source = p->source_count,
                                         .first_cell = p->cell_count,
                                         .first_part = p->part_count}};
    uint32_t input = text != GB_SCHEMA_NONE ? text : format != GB_SCHEMA_NONE ? format : parts;
    if (text != GB_SCHEMA_NONE) {
        struct gb_config_value v = value(d, text);
        r = v.kind != GB_CONFIG_STRING
                ? problem(d, text, -EINVAL, "text must be a string")
                : binding_literal(&b, v.text, (struct gb_decl_origin){text, 0, v.text.length});
    } else if (format != GB_SCHEMA_NONE)
        r = binding_compile_format(&b, format, &selected);
    else
        r = binding_compile_parts(&b, parts, &selected);
    if (!r && caret != GB_SCHEMA_NONE) {
        if (value(d, caret).kind == GB_CONFIG_STRING && equal(value(d, caret).text, "end"))
            node->flags |= GB_NODE_IME_END;
        else {
            static const char *const keys[] = {"column", "virtual_space"};
            struct gb_bytes column;
            bool virtual_space = false;
            uint32_t spaces = member(d, caret, "virtual_space"), field = member(d, caret, "column");
            if (!(r = fields(d, caret, keys, 2)) && !(r = string(d, field, false, &column)) &&
                (spaces == GB_SCHEMA_NONE || !(r = boolean(d, spaces, &virtual_space))) &&
                !(r = binding_cell(&b, &selected, column, field, &node->text.caret_cell))) {
                node->flags |= GB_NODE_IME_CELL | (virtual_space ? GB_NODE_IME_SPACES : 0);
            }
        }
    }
    if (!r && !b.plan.part_count && !(node->flags & GB_NODE_IME_CELL)) {
        node->literal = (typeof(node->literal)){b.literal_start, b.literal_length, input};
    } else if (!r) {
        r = binding_flush_literal(&b);
        if (!r && p->plan_count == UINT32_MAX)
            r = -EOVERFLOW;
        if (!r)
            r = grow(d, (void **)&p->plans, &p->plan_capacity, p->plan_count + 1,
                     sizeof(*p->plans));
        if (!r) {
            node->text.plan = p->plan_count;
            p->plans[p->plan_count++] = b.plan;
            node->flags |= GB_NODE_CONTENT_PLAN;
            if ((b.plan.flags & GB_BIND_CURRENT_ROW) && !(node->flags & GB_NODE_ROW_CONTEXT))
                node->flags |= GB_NODE_REQUIRES_ROW;
        }
    }
    while (b.pages) {
        struct binding_page *page = b.pages;
        b.pages = page->next;
        d->allocation -= sizeof(*page);
        free_sized(page, sizeof(*page));
    }
    return r;
}
