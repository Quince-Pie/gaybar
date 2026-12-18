#include "action_binding.h"
#include "protocol/configuration_private.h"
#include "protocol/utf8.h"
#include <errno.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct action_memory {
    size_t references, used, limit;
};
struct gb_action_image {
    struct action_memory *memory;
    size_t references, allocation;
    struct gb_action view;
    uint8_t data[];
};
struct source {
    struct gb_model *model;
    uint32_t row;
    bool stale, hinted, checked;
};
static_assert(sizeof(struct source) == 16);
enum phase { IDLE, RESOLVE, ALLOCATE, NAME, NODE, KEY, TEXT, DONE };
struct gb_action_builder {
    struct action_memory *memory;
    struct gb_declarations *declarations;
    const struct gb_decl_action *action;
    struct gb_decl_action_program program;
    struct source *sources;
    struct gb_model_value *values;
    void *workspace;
    size_t capacity, needed;
    struct gb_action_events events;
    struct gb_action_image *candidate;
    struct gb_bytes name;
    struct gb_config_value value;
    uint64_t row;
    uint32_t source_count, dynamic, text_bytes, limit, at, key_at, text_at, copied;
    enum phase phase;
    struct gb_action_build_error error;
};
static void memory_release(struct action_memory *m)
{
    if (--m->references)
        return;
    if (m->used != sizeof(*m))
        abort();
    free(m);
}
void gb_action_image_acquire(struct gb_action_image *image)
{
    if (image && image->references++ == SIZE_MAX)
        abort();
}
void gb_action_image_release(struct gb_action_image *image)
{
    if (!image || --image->references)
        return;
    struct action_memory *m = image->memory;
    m->used -= image->allocation;
    free(image);
    memory_release(m);
}
const struct gb_action *gb_action_image_view(const struct gb_action_image *image)
{
    return image ? &image->view : nullptr;
}
static void release_inputs(struct gb_action_builder *b)
{
    for (uint32_t i = 0; i < b->source_count; ++i)
        gb_model_release(b->sources[i].model);
    b->source_count = 0;
    gb_declarations_destroy(&b->declarations);
    b->action = nullptr;
    b->program = (struct gb_decl_action_program){};
}
void gb_action_builder_cancel(struct gb_action_builder *b)
{
    if (!b)
        return;
    release_inputs(b);
    gb_action_image_release(b->candidate);
    b->candidate = nullptr;
    b->phase = IDLE;
}
void gb_action_builder_destroy(struct gb_action_builder **out)
{
    if (!out || !*out)
        return;
    struct gb_action_builder *b = *out;
    *out = nullptr;
    gb_action_builder_cancel(b);
    struct action_memory *m = b->memory;
    m->used -= sizeof(*b) + b->capacity;
    free(b->workspace);
    free(b);
    memory_release(m);
}
size_t gb_action_builder_allocation(const struct gb_action_builder *b)
{
    return b ? b->memory->used : 0;
}
int gb_action_builder_create(struct gb_action_builder **out, size_t budget)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    size_t minimum = sizeof(struct action_memory) + sizeof(struct gb_action_builder);
    if (budget < minimum)
        return -ENOSPC;
    struct action_memory *m = malloc(sizeof(*m));
    struct gb_action_builder *b = calloc(1, sizeof(*b));
    if (!m || !b) {
        free(m);
        free(b);
        return -ENOMEM;
    }
    *m = (struct action_memory){1, minimum, budget};
    b->memory = m;
    *out = b;
    return 0;
}
static int resize(struct gb_action_builder *b, size_t size, uint32_t sources)
{
    struct action_memory *m = b->memory;
    if (size > m->limit - (m->used - b->capacity))
        return -ENOSPC;
    void *p = nullptr;
    if (size) {
        p = realloc(b->workspace, size);
        if (!p)
            return -ENOMEM;
    } else
        free(b->workspace);
    m->used = m->used - b->capacity + size;
    b->workspace = p;
    b->capacity = size;
    b->sources = p;
    b->values = p ? (void *)((uint8_t *)p + (size_t)sources * sizeof(struct source)) : nullptr;
    return 0;
}
static bool valid_event(uint32_t field, const struct gb_action_event_value *value)
{
    if (!value->present)
        return true;
    if (field == GB_EVENT_TEXT || field == GB_EVENT_ACTIVATION_TOKEN)
        return value->kind == GB_CONFIG_STRING;
    if (field <= GB_EVENT_NORMALIZED_Y ||
        (field == GB_EVENT_VALUE && value->kind == GB_CONFIG_F64)) {
        double number;
        memcpy(&number, &value->bits, sizeof(number));
        return value->kind == GB_CONFIG_F64 && isfinite(number);
    }
    return value->kind ==
           (field == GB_EVENT_VALUE || field == GB_EVENT_SCREEN_X || field == GB_EVENT_SCREEN_Y
                ? GB_CONFIG_I64
                : GB_CONFIG_U64);
}
int gb_action_builder_begin(struct gb_action_builder *b, struct gb_declarations *d,
                            uint32_t action_id, const struct gb_binding_source *sources,
                            uint32_t count, bool has_row, uint64_t row,
                            const struct gb_action_events *events, uint32_t limit)
{
    if (!b || !d || (count && !sources))
        return -EINVAL;
    if (b->phase != IDLE)
        return -EBUSY;
    const struct gb_decl_action *action = gb_declarations_action(d, action_id);
    if (action && gb_action_is_popup(action))
        return -ENOTSUP;
    struct gb_decl_action_program p;
    int r = gb_declarations_action_program(d, action_id, &p);
    if (r || !action || count != p.bindings.source_count || (p.bindings.requires_row && !has_row) ||
        (p.events && !events))
        return r ? r : -EINVAL;
    struct gb_config_value name;
    if (gb_config_get(gb_declarations_input(d), action->name, &name))
        return -EPROTO;
    uint64_t minimum = 4 + (uint64_t)name.text.length + GB_CONFIG_HEADER +
                       (uint64_t)p.count * GB_CONFIG_NODE + p.key_bytes + p.text_bytes;
    if (minimum > limit)
        return -EMSGSIZE;
    for (uint32_t i = 0; i < GB_EVENT_FIELDS; ++i)
        if ((p.events & (1u << i)) && !valid_event(i, &events->values[i]))
            return -EINVAL;
    struct gb_bytes text = {};
    if (((p.events & (1u << GB_EVENT_TEXT)) && events->values[GB_EVENT_TEXT].present) ||
        ((p.events & (1u << GB_EVENT_ACTIVATION_TOKEN)) &&
         events->values[GB_EVENT_ACTIVATION_TOKEN].present)) {
        text = events->text;
        if (text.length > limit - minimum)
            return -EMSGSIZE;
        if (text.length &&
            (!text.data || gb_utf8_portable_prefix(text.data, text.length) != text.length))
            return -EILSEQ;
    }
    size_t source_bytes, value_bytes, needed;
    if (ckd_mul(&source_bytes, (size_t)count, sizeof(struct source)) ||
        ckd_mul(&value_bytes, (size_t)p.bindings.cell_count, sizeof(struct gb_model_value)) ||
        ckd_add(&needed, source_bytes, value_bytes) || ckd_add(&needed, needed, text.length))
        return -EOVERFLOW;
    if (needed > b->capacity && (r = resize(b, needed, count)))
        return r;
    b->sources = b->workspace;
    b->values = b->workspace ? (void *)((uint8_t *)b->workspace + source_bytes) : nullptr;
    /* Store an offset-independent extent. resize() can move this workspace
     * when reclaiming spare capacity to admit the encoded image. */
    b->events.text = (struct gb_bytes){.length = text.length};
    if (text.length)
        memcpy((uint8_t *)b->workspace + needed - text.length, text.data, text.length);
    if (value_bytes)
        memset(b->values, 0, value_bytes);
    for (uint32_t i = 0; i < count; ++i) {
        b->sources[i] = (struct source){sources[i].model, sources[i].current_row, sources[i].stale,
                                        sources[i].current_row_known, false};
        if (sources[i].model)
            gb_model_acquire(sources[i].model);
    }
    gb_declarations_acquire(d);
    b->declarations = d;
    b->action = action;
    b->program = p;
    b->needed = needed;
    b->source_count = count;
    b->name = name.text;
    b->row = row;
    b->dynamic = p.dynamic;
    b->text_bytes = p.text_bytes;
    b->limit = limit;
    b->at = b->key_at = b->text_at = b->copied = 0;
    b->error = (struct gb_action_build_error){};
    for (uint32_t i = 0; i < GB_EVENT_FIELDS; ++i)
        if (p.events & (1u << i))
            b->events.values[i] = events->values[i];
    b->phase = RESOLVE;
    return 0;
}
static int resolve_cell(struct gb_action_builder *b, uint32_t index)
{
    struct gb_model_value *out = &b->values[index];
    if (out->present)
        return 0;
    const struct gb_binding_code_cell *cell = &b->program.bindings.cells[index];
    struct source *source = &b->sources[cell->source];
    if (!source->model)
        return -ENODATA;
    if (source->stale)
        return -ESTALE;
    uint32_t row, column;
    int r;
    if (cell->flags & GB_BIND_CURRENT_ROW) {
        if (!source->checked) {
            if (source->hinted) {
                if (source->row >= gb_model_rows(source->model) ||
                    gb_model_row_id(source->model, source->row) != b->row)
                    return -ESTALE;
            } else if ((r = gb_model_find_row(source->model, b->row, &source->row)))
                return r;
            source->checked = true;
        }
        row = source->row;
    } else if ((r = gb_model_find_row(source->model, cell->row, &row)))
        return r;
    /* An action's row-identity operand shares the column operand's source and
     * row validation. Model column names are nonempty. */
    if (!cell->column_length) {
        *out = (struct gb_model_value){
            .kind = GB_VALUE_U64, .present = true, .integer = gb_model_row_id(source->model, row)};
        return 0;
    }
    r = gb_model_find_column(
        source->model,
        (struct gb_bytes){b->program.bindings.strings.data + cell->column, cell->column_length},
        &column);
    if (r)
        return r;
    r = gb_model_get(source->model, row, column, out);
    return r ? r : out->present ? 0 : -ENODATA;
}
static int argument_value(struct gb_action_builder *b, uint32_t index, struct gb_config_value *out)
{
    const struct gb_argument_node *node = &b->program.nodes[index];
    const struct gb_config *input = gb_declarations_input(b->declarations);
    struct gb_config_value origin, v = {};
    int r = gb_config_get(input, gb_argument_source(node), &origin);
    if (r)
        return r;
    switch (gb_argument_kind(node)) {
    case GB_ARGUMENT_LITERAL:
        if ((r = gb_config_get(input, node->a, &v)))
            return r;
        break;
    case GB_ARGUMENT_CELL: {
        if ((r = resolve_cell(b, node->a)))
            return r;
        const struct gb_model_value *value = &b->values[node->a];
        if (value->kind == GB_VALUE_TEXT) {
            v.kind = GB_CONFIG_STRING;
            v.text = value->text;
        } else if (value->kind == GB_VALUE_U64) {
            v.kind = GB_CONFIG_U64;
            v.bits = value->integer;
        } else if (value->kind == GB_VALUE_BOOL) {
            v.kind = GB_CONFIG_BOOL;
            v.bits = value->boolean;
        } else if (value->kind == GB_VALUE_F64) {
            v.kind = GB_CONFIG_F64;
            memcpy(&v.bits, &value->real, 8);
        } else
            return -EPROTO;
        break;
    }
    case GB_ARGUMENT_EVENT: {
        const struct gb_action_event_value *value = &b->events.values[node->a];
        if (!value->present)
            return -ENODATA;
        v.kind = value->kind;
        if (node->a == GB_EVENT_TEXT || node->a == GB_EVENT_ACTIVATION_TOKEN) {
            v.text.length = b->events.text.length;
            v.text.data =
                v.text.length ? (uint8_t *)b->workspace + b->needed - v.text.length : nullptr;
        } else
            v.bits = value->bits;
        break;
    }
    case GB_ARGUMENT_TABLE:
    case GB_ARGUMENT_ARRAY:
        v.kind = gb_argument_kind(node) == GB_ARGUMENT_TABLE ? GB_CONFIG_TABLE : GB_CONFIG_ARRAY;
        v.children = (typeof(v.children)){node->a, node->b};
        break;
    default:
        return -EPROTO;
    }
    v.key = index ? origin.key : (struct gb_bytes){};
    v.start = origin.start;
    v.end = origin.end;
    *out = v;
    return 0;
}
static int failed(struct gb_action_builder *b, int error, uint32_t argument)
{
    uint32_t source = argument < b->program.count ? gb_argument_source(&b->program.nodes[argument])
                                                  : b->action->source;
    struct gb_config_value origin;
    if (gb_config_get(gb_declarations_input(b->declarations), source, &origin))
        abort();
    gb_action_builder_cancel(b);
    b->error = (struct gb_action_build_error){error, argument, source, origin.start, origin.end};
    return error;
}
static uint64_t image_size(const struct gb_action_builder *b)
{
    return 4 + (uint64_t)b->name.length + GB_CONFIG_HEADER +
           (uint64_t)b->program.count * GB_CONFIG_NODE + b->program.key_bytes + b->text_bytes;
}
static int allocate_image(struct gb_action_builder *b)
{
    uint64_t length = image_size(b);
    size_t allocation;
    if (length > b->limit)
        return -EMSGSIZE;
    if (ckd_add(&allocation, sizeof(struct gb_action_image), (size_t)length))
        return -EOVERFLOW;
    struct action_memory *m = b->memory;
    if (allocation > m->limit - m->used && b->needed < b->capacity) {
        int r = resize(b, b->needed, b->source_count);
        if (r)
            return r;
    }
    if (allocation > m->limit - m->used)
        return -ENOSPC;
    if (m->references == SIZE_MAX)
        return -EOVERFLOW;
    struct gb_action_image *image = malloc(allocation);
    if (!image)
        return -ENOMEM;
    *image = (struct gb_action_image){.memory = m, .references = 1, .allocation = allocation};
    ++m->references;
    m->used += allocation;
    uint32_t prefix = 4 + b->name.length;
    uint8_t *bytes = image->data + prefix;
    gb_put_u32(image->data, b->name.length);
    const struct gb_config *input = gb_declarations_input(b->declarations);
    gb_config_header_write(bytes, b->program.count, b->program.key_bytes, b->text_bytes,
                           input->origin_limit);
    uint32_t keys = GB_CONFIG_HEADER + b->program.count * GB_CONFIG_NODE;
    image->view = (struct gb_action){.image = {image->data, (uint32_t)length},
                                     .name = {image->data + 4, b->name.length},
                                     .arguments = {.image = {bytes, (uint32_t)length - prefix},
                                                   .count = b->program.count,
                                                   .keys = keys,
                                                   .text = keys + b->program.key_bytes,
                                                   .origin_limit = input->origin_limit}};
    b->candidate = image;
    return 0;
}
static bool copy_bytes(uint8_t *to, struct gb_bytes source, uint32_t *at, uint32_t *budget)
{
    uint32_t n = source.length - *at;
    if (n > *budget)
        n = *budget;
    if (n)
        memcpy(to + *at, source.data + *at, n);
    *at += n;
    *budget -= n;
    return *at == source.length;
}
int gb_action_builder_progress(struct gb_action_builder *b, uint32_t steps, uint32_t bytes)
{
    if (!b || !steps || !bytes)
        return -EINVAL;
    if (b->phase == IDLE)
        return -EALREADY;
    while (steps && b->phase != DONE) {
        int r;
        if (b->phase == RESOLVE) {
            if (b->dynamic == GB_SCHEMA_NONE) {
                b->phase = ALLOCATE;
                continue;
            }
            uint32_t index = b->dynamic;
            struct gb_config_value value;
            r = argument_value(b, index, &value);
            if (r)
                return failed(b, r, index);
            if (gb_config_textual(value.kind) &&
                ckd_add(&b->text_bytes, b->text_bytes, value.text.length))
                return failed(b, -EOVERFLOW, index);
            if (image_size(b) > b->limit)
                return failed(b, -EMSGSIZE, index);
            b->dynamic = b->program.nodes[index].b;
            --steps;
        } else if (b->phase == ALLOCATE) {
            r = allocate_image(b);
            if (r)
                return failed(b, r, GB_SCHEMA_NONE);
            b->phase = NAME;
            --steps;
        } else if (b->phase == NAME) {
            if (!copy_bytes(b->candidate->data + 4, b->name, &b->copied, &bytes))
                return 0;
            b->copied = 0;
            b->phase = NODE;
        } else if (b->phase == NODE) {
            if (b->at == b->program.count) {
                if (b->key_at != b->program.key_bytes || b->text_at != b->text_bytes)
                    abort();
                b->phase = DONE;
                break;
            }
            r = argument_value(b, b->at, &b->value);
            if (r)
                return failed(b, r, b->at);
            uint8_t *base = b->candidate->data + 4 + b->name.length;
            gb_config_node_write(base + GB_CONFIG_HEADER + (size_t)b->at * GB_CONFIG_NODE,
                                 &b->value, b->key_at, b->text_at);
            b->phase = KEY;
            --steps;
        } else if (b->phase == KEY) {
            const struct gb_config *v = &b->candidate->view.arguments;
            if (!copy_bytes(b->candidate->data + 4 + b->name.length + v->keys + b->key_at,
                            b->value.key, &b->copied, &bytes))
                return 0;
            b->key_at += b->value.key.length;
            b->copied = 0;
            b->phase = TEXT;
        } else if (b->phase == TEXT) {
            if (gb_config_textual(b->value.kind)) {
                const struct gb_config *v = &b->candidate->view.arguments;
                if (!copy_bytes(b->candidate->data + 4 + b->name.length + v->text + b->text_at,
                                b->value.text, &b->copied, &bytes))
                    return 0;
                b->text_at += b->value.text.length;
            }
            b->copied = 0;
            ++b->at;
            b->phase = NODE;
        }
    }
    return b->phase == DONE ? 1 : 0;
}
bool gb_action_builder_busy(const struct gb_action_builder *b)
{
    return b && b->phase != IDLE;
}
int gb_action_builder_take(struct gb_action_builder *b, struct gb_action_image **out)
{
    if (!b || !out)
        return -EINVAL;
    if (b->phase != DONE)
        return 0;
    *out = b->candidate;
    b->candidate = nullptr;
    release_inputs(b);
    b->phase = IDLE;
    return 1;
}
struct gb_action_build_error gb_action_builder_error(const struct gb_action_builder *b)
{
    return b ? b->error : (struct gb_action_build_error){.error = -EINVAL};
}
