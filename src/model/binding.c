#include "binding.h"
#include "binding_program.h"
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <simdutf_c.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum : uint32_t { GB_BINDING_DEFAULT_STEPS = 64, GB_BINDING_DEFAULT_BYTES = 65536 };
static thread_local uint32_t binding_turn_steps = GB_BINDING_DEFAULT_STEPS;
static thread_local uint32_t binding_turn_bytes = GB_BINDING_DEFAULT_BYTES;

void gb_binding_set_turn_budget_for_test(uint32_t steps, uint32_t bytes)
{
    binding_turn_steps = steps ? steps : GB_BINDING_DEFAULT_STEPS;
    binding_turn_bytes = bytes ? bytes : GB_BINDING_DEFAULT_BYTES;
}
static_assert(DBL_MANT_DIG == 53 && DBL_MIN_EXP == -1021 && DBL_MAX_EXP == 1024);
static_assert(LDBL_MANT_DIG >= 64 && LDBL_MAX_EXP > DBL_MAX_EXP + 7);
struct gb_text_budget {
    size_t references, used, limit;
};
struct gb_text_snapshot {
    uint64_t revision;
    size_t references;
    uint32_t length, capacity;
    struct gb_text_budget *budget;
    uint8_t bytes[];
};
struct gb_binding {
    struct gb_binding_cell *cells;
    struct gb_binding_part *parts;
    struct gb_binding_source *sources;
    struct gb_model_value *values;
    uint8_t *strings;
    struct gb_binding_program program;
    uint64_t row_context;
    struct gb_text_snapshot *current, *scratch;
    struct gb_text_budget *budget;
    locale_t locale;
    uint32_t source_count, cell_count, part_count, quota, index, compared;
    uint32_t source_capacity, value_capacity;
    uint32_t length;
    struct gb_bytes fragment;
    uint32_t position, zeros;
    const char *suffix;
    char number[1408];
    bool different, prepared, executor, resolved;
    enum { IDLE, RESOLVE, EMIT, COPY_PREFIX, COMPARE } phase;
};
int gb_text_budget_create(struct gb_text_budget **out, size_t bytes)
{
    if (!out)
        return -EINVAL;
    if (bytes < sizeof(struct gb_text_budget))
        return -ENOSPC;
    struct gb_text_budget *budget = malloc(sizeof(*budget));
    if (!budget)
        return -ENOMEM;
    *budget = (struct gb_text_budget){1, sizeof(*budget), bytes};
    *out = budget;
    return 0;
}
static void budget_acquire(struct gb_text_budget *budget)
{
    if (budget && budget->references++ == SIZE_MAX)
        abort();
}
void gb_text_budget_release(struct gb_text_budget *budget)
{
    if (budget && !--budget->references) {
        if (budget->used != sizeof(*budget))
            abort();
        free(budget);
    }
}
size_t gb_text_budget_used(const struct gb_text_budget *budget)
{
    return budget ? budget->used : 0;
}
void gb_text_snapshot_acquire(struct gb_text_snapshot *s)
{
    if (s) {
        if (s->references == SIZE_MAX)
            abort();
        ++s->references;
    }
}
void gb_text_snapshot_release(struct gb_text_snapshot *s)
{
    if (s && !--s->references) {
        struct gb_text_budget *budget = s->budget;
        if (budget)
            budget->used -= sizeof(*s) + s->capacity;
        free(s);
        gb_text_budget_release(budget);
    }
}
struct gb_bytes gb_text_snapshot_bytes(const struct gb_text_snapshot *s)
{
    return s ? (struct gb_bytes){s->bytes, s->length} : (struct gb_bytes){};
}
uint64_t gb_text_snapshot_revision(const struct gb_text_snapshot *s)
{
    return s ? s->revision : 0;
}
size_t gb_text_snapshot_allocation(const struct gb_text_snapshot *s)
{
    return s ? sizeof(*s) + s->capacity : 0;
}
struct gb_text_snapshot *gb_binding_snapshot(struct gb_binding *b)
{
    if (!b)
        return nullptr;
    gb_text_snapshot_acquire(b->current);
    return b->current;
}
bool gb_binding_busy(const struct gb_binding *b)
{
    return b && b->phase != IDLE;
}
void gb_binding_destroy(struct gb_binding **handle)
{
    if (!handle || !*handle)
        return;
    struct gb_binding *b = *handle;
    for (uint32_t i = 0; i < b->source_count; ++i)
        gb_model_release(b->sources[i].model);
    gb_text_snapshot_release(b->current);
    gb_text_snapshot_release(b->scratch);
    gb_text_budget_release(b->budget);
    if (b->locale)
        freelocale(b->locale);
    free(b->sources);
    free(b->values);
    free(b->cells);
    free(b->parts);
    free(b->strings);
    free(b);
    *handle = nullptr;
}
static bool valid_text(struct gb_bytes s)
{
    return !s.length || (s.data && simdutf_validate_utf8((const char *)s.data, s.length));
}
int gb_binding_from_prepared(struct gb_binding **out, const struct gb_binding_program *program,
                             bool has_row, uint64_t row, uint32_t quota)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!program || !quota || (program->requires_row && !has_row) ||
        (program->cell_count && !program->cells) || (program->part_count && !program->parts) ||
        (program->strings.length && !program->strings.data))
        return -EINVAL;
    struct gb_binding *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->sources = calloc(program->source_count ? program->source_count : 1, sizeof(*b->sources));
    b->values = calloc(program->cell_count ? program->cell_count : 1, sizeof(*b->values));
    b->locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!b->sources || !b->values || !b->locale) {
        gb_binding_destroy(&b);
        return -ENOMEM;
    }
    b->program = *program;
    b->prepared = true;
    b->row_context = row;
    b->source_count = program->source_count;
    b->cell_count = program->cell_count;
    b->part_count = program->part_count;
    b->quota = quota;
    *out = b;
    return 0;
}
static struct gb_bytes program_text(const struct gb_binding *b, uint32_t at, uint32_t length)
{
    return length ? (struct gb_bytes){b->program.strings.data + at, length} : (struct gb_bytes){};
}
static const struct gb_binding_cell *cell_at(const struct gb_binding *b, uint32_t index,
                                             struct gb_binding_cell *temporary)
{
    if (!b->prepared)
        return &b->cells[index];
    const struct gb_binding_code_cell *cell = &b->program.cells[index];
    *temporary = (struct gb_binding_cell){
        .row = cell->flags & GB_BIND_CURRENT_ROW ? b->row_context : cell->row,
        .source = cell->source,
        .column = program_text(b, cell->column, cell->column_length)};
    return temporary;
}
static const struct gb_binding_part *part_at(const struct gb_binding *b, uint32_t index,
                                             struct gb_binding_part *temporary)
{
    if (!b->prepared)
        return &b->parts[index];
    const struct gb_binding_code_part *part = &b->program.parts[index];
    *temporary = (struct gb_binding_part){.format = part->format,
                                          .cell = part->operand,
                                          .precision = part->precision,
                                          .text = program_text(b, part->text, part->text_length)};
    return temporary;
}
int gb_binding_create(struct gb_binding **out, uint32_t sources,
                      const struct gb_binding_cell *cells, uint32_t cell_count,
                      const struct gb_binding_part *parts, uint32_t part_count, uint32_t quota)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!quota || (cell_count && !cells) || (part_count && !parts))
        return -EINVAL;
    size_t strings = 0;
    for (uint32_t i = 0; i < cell_count; ++i)
        if (cells[i].source >= sources || !gb_model_identifier(cells[i].column) ||
            ckd_add(&strings, strings, cells[i].column.length))
            return -EINVAL;
    for (uint32_t i = 0; i < part_count; ++i)
        if (parts[i].format < GB_BIND_LITERAL || parts[i].format > GB_BIND_STALE ||
            (parts[i].format == GB_BIND_STALE && parts[i].source >= sources) ||
            (parts[i].format != GB_BIND_LITERAL && parts[i].format != GB_BIND_STALE &&
             parts[i].cell >= cell_count) ||
            !valid_text(parts[i].text) || ckd_add(&strings, strings, parts[i].text.length))
            return -EINVAL;
    struct gb_binding *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->sources = calloc(sources ? sources : 1, sizeof(*b->sources));
    b->cells = calloc(cell_count ? cell_count : 1, sizeof(*b->cells));
    b->values = calloc(cell_count ? cell_count : 1, sizeof(*b->values));
    b->parts = calloc(part_count ? part_count : 1, sizeof(*b->parts));
    b->strings = malloc(strings ? strings : 1);
    b->locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!b->sources || !b->cells || !b->values || !b->parts || !b->strings || !b->locale) {
        gb_binding_destroy(&b);
        return -ENOMEM;
    }
    b->source_count = sources;
    b->cell_count = cell_count;
    b->part_count = part_count;
    b->quota = quota;
    uint8_t *at = b->strings;
    for (uint32_t i = 0; i < cell_count; ++i) {
        b->cells[i] = cells[i];
        memcpy(at, cells[i].column.data, cells[i].column.length);
        b->cells[i].column.data = at;
        at += cells[i].column.length;
    }
    for (uint32_t i = 0; i < part_count; ++i) {
        b->parts[i] = parts[i];
        if (parts[i].text.length)
            memcpy(at, parts[i].text.data, parts[i].text.length);
        b->parts[i].text.data = at;
        at += parts[i].text.length;
    }
    *out = b;
    return 0;
}
static int scratch_reserve(struct gb_binding *b, uint32_t required)
{
    if (b->scratch && required <= b->scratch->capacity)
        return 0;
    if (required > b->quota)
        return -EMSGSIZE;
    uint32_t capacity = b->scratch ? b->scratch->capacity : 0;
    uint32_t next = capacity ? (capacity > b->quota / 2 ? b->quota : capacity * 2)
                             : (b->quota < 64 ? b->quota : 64);
    if (next < required)
        next = required;
    if (!required)
        next = 0;
    size_t bytes;
    if (ckd_add(&bytes, sizeof(*b->scratch), next))
        return -EOVERFLOW;
    size_t old = b->scratch ? sizeof(*b->scratch) + capacity : 0;
    if (b->budget && bytes - old > b->budget->limit - b->budget->used) {
        next = required; /* Geometric spare capacity must not reject live output. */
        bytes = sizeof(*b->scratch) + (size_t)next;
        if (bytes - old > b->budget->limit - b->budget->used)
            return -ENOSPC;
    }
    void *grown = realloc(b->scratch, bytes);
    if (!grown)
        return -ENOMEM;
    if (!b->scratch) {
        *(struct gb_text_snapshot *)grown =
            (struct gb_text_snapshot){.references = 1, .budget = b->budget};
        budget_acquire(b->budget);
    }
    b->scratch = grown;
    b->scratch->capacity = next;
    if (b->budget)
        b->budget->used += bytes - old;
    return 0;
}
static void reset(struct gb_binding *b)
{
    b->length = 0;
    b->index = b->position = b->zeros = b->compared = 0;
    b->fragment = (struct gb_bytes){};
    b->suffix = nullptr;
    b->different = false;
    b->phase = RESOLVE;
}
int gb_binding_begin(struct gb_binding *b, const struct gb_binding_source *sources, uint32_t count)
{
    if (!b || count != b->source_count || (count && !sources))
        return -EINVAL;
    if (b->phase != IDLE)
        return -EBUSY;
    for (uint32_t i = 0; i < count; ++i)
        if (sources[i].current_row_known &&
            (!b->prepared || !b->program.requires_row || !sources[i].model ||
             sources[i].current_row >= gb_model_rows(sources[i].model) ||
             gb_model_row_id(sources[i].model, sources[i].current_row) != b->row_context))
            return -EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_binding_source next = sources[i];
        if (b->prepared && b->program.requires_row && !next.current_row_known && next.model &&
            next.model == b->sources[i].model && b->sources[i].current_row_known) {
            next.current_row_known = true;
            next.current_row = b->sources[i].current_row;
        }
        if (next.model)
            gb_model_acquire(next.model);
        gb_model_release(b->sources[i].model);
        b->sources[i] = next;
    }
    reset(b);
    return 0;
}
int gb_binding_executor_create(struct gb_binding **out, uint32_t quota,
                               struct gb_text_budget *budget)
{
    if (!out || !quota)
        return -EINVAL;
    struct gb_binding *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!b->locale) {
        free(b);
        return -ENOMEM;
    }
    b->prepared = b->executor = true;
    b->quota = quota;
    b->budget = budget;
    budget_acquire(budget);
    *out = b;
    return 0;
}
int gb_binding_executor_size(uint32_t sources, uint32_t cells, size_t *bytes)
{
    size_t a, b, total;
    if (!bytes)
        return -EINVAL;
    if (ckd_mul(&a, sources, sizeof(struct gb_binding_source)) ||
        ckd_mul(&b, cells, sizeof(struct gb_model_value)) ||
        ckd_add(&total, sizeof(struct gb_binding), a) || ckd_add(&total, total, b))
        return -EOVERFLOW;
    *bytes = total;
    return 0;
}
static int reserve_executor(struct gb_binding *b, uint32_t sources, uint32_t cells, bool preserve)
{
    if (!b || !b->executor)
        return -EINVAL;
    if (b->phase != IDLE)
        return -EBUSY;
    struct gb_binding_source *next_sources = nullptr;
    struct gb_model_value *next_values = nullptr;
    size_t bytes;
    if (sources > b->source_capacity) {
        if (ckd_mul(&bytes, sources, sizeof(*next_sources)))
            return -EOVERFLOW;
        next_sources = malloc(bytes);
        if (!next_sources)
            return -ENOMEM;
    }
    if (cells > b->value_capacity) {
        if (ckd_mul(&bytes, cells, sizeof(*next_values))) {
            free(next_sources);
            return -EOVERFLOW;
        }
        next_values = malloc(bytes);
        if (!next_values) {
            free(next_sources);
            return -ENOMEM;
        }
    }
    if (next_sources) {
        if (b->source_count)
            memcpy(next_sources, b->sources, (size_t)b->source_count * sizeof(*next_sources));
        free(b->sources);
        b->sources = next_sources;
        b->source_capacity = sources;
    }
    if (next_values) {
        if (preserve && b->resolved && b->cell_count)
            memcpy(next_values, b->values, (size_t)b->cell_count * sizeof(*next_values));
        free(b->values);
        b->values = next_values;
        b->value_capacity = cells;
    }
    return 0;
}
int gb_binding_executor_reserve(struct gb_binding *b, uint32_t sources, uint32_t cells)
{
    return reserve_executor(b, sources, cells, true);
}
int gb_binding_executor_begin(struct gb_binding *b, const struct gb_binding_program *program,
                              bool has_row, uint64_t row, const struct gb_binding_source *sources,
                              uint32_t count, struct gb_text_snapshot *previous)
{
    if (!b || !b->executor || !program || count != program->source_count || (count && !sources) ||
        (program->requires_row && !has_row) || (program->cell_count && !program->cells) ||
        (program->part_count && !program->parts) ||
        (program->strings.length && !program->strings.data) || (previous && previous == b->scratch))
        return -EINVAL;
    if (b->phase != IDLE)
        return -EBUSY;
    for (uint32_t i = 0; i < count; ++i)
        if (sources[i].current_row_known &&
            (!program->requires_row || !sources[i].model ||
             sources[i].current_row >= gb_model_rows(sources[i].model) ||
             gb_model_row_id(sources[i].model, sources[i].current_row) != row))
            return -EINVAL;
    int admitted = reserve_executor(b, count, program->cell_count, false);
    if (admitted)
        return admitted;
    for (uint32_t i = 0; i < count; ++i)
        if (sources[i].model)
            gb_model_acquire(sources[i].model);
    for (uint32_t i = 0; i < b->source_count; ++i)
        gb_model_release(b->sources[i].model);
    if (count)
        memcpy(b->sources, sources, (size_t)count * sizeof(*sources));
    gb_text_snapshot_acquire(previous);
    gb_text_snapshot_release(b->current);
    b->current = previous;
    b->resolved = false;
    b->program = *program;
    b->row_context = row;
    b->source_count = count;
    b->cell_count = program->cell_count;
    b->part_count = program->part_count;
    reset(b);
    return 0;
}
void gb_binding_executor_cancel(struct gb_binding *b)
{
    if (!b || !b->executor)
        return;
    b->resolved = false;
    b->phase = IDLE;
    for (uint32_t i = 0; i < b->source_count; ++i) {
        gb_model_release(b->sources[i].model);
        b->sources[i] = (struct gb_binding_source){0};
    }
    gb_text_snapshot_release(b->scratch);
    b->scratch = nullptr;
    gb_text_snapshot_release(b->current);
    b->current = nullptr;
}
static int format(struct gb_binding *b, const struct gb_binding_part *part)
{
    b->fragment = part->text;
    b->position = b->zeros = 0;
    b->suffix = nullptr;
    if (part->format == GB_BIND_LITERAL)
        return 0;
    if (part->format == GB_BIND_STALE) {
        if (!b->sources[part->source].stale)
            b->fragment.length = 0;
        return 0;
    }
    struct gb_model_value v = b->values[part->cell];
    if (!v.present)
        return 0;
    if (part->format == GB_BIND_VALUE) {
        if (v.kind == GB_VALUE_TEXT) {
            b->fragment = v.text;
            return 0;
        }
        if (v.kind == GB_VALUE_BOOL) {
            b->fragment = v.boolean ? GB_BYTES_LITERAL("true") : GB_BYTES_LITERAL("false");
            return 0;
        }
        if (v.kind == GB_VALUE_U64) {
            int n = snprintf(b->number, sizeof(b->number), "%" PRIu64, v.integer);
            if (n < 0 || (size_t)n >= sizeof(b->number))
                return -EOVERFLOW;
            b->fragment = (struct gb_bytes){(const uint8_t *)b->number, (uint32_t)n};
            return 0;
        }
    }
    if ((part->format == GB_BIND_IEC && v.kind != GB_VALUE_U64) ||
        (part->format != GB_BIND_IEC && v.kind != GB_VALUE_F64))
        return 0;
    if (part->precision > b->quota)
        return -EMSGSIZE;
    long double number;
    unsigned exact;
    if (part->format == GB_BIND_IEC) {
        static const char *const suffixes[] = {" B",   " KiB", " MiB", " GiB",
                                               " TiB", " PiB", " EiB"};
        unsigned unit = 0;
        uint64_t threshold = 1024;
        while (unit < 6 && v.integer >= threshold) {
            ++unit;
            if (unit < 6)
                threshold *= 1024;
        }
        number = ldexpl((long double)v.integer, -(int)(unit * 10));
        exact = unit * 10;
        b->suffix = suffixes[unit];
    } else {
        number = (long double)v.real;
        if (part->format == GB_BIND_PERCENT) {
            number *= 100;
            b->suffix = "%";
        }
        exact = 1074;
    }
    uint32_t precision = part->precision < exact ? part->precision : exact;
    locale_t previous = uselocale(b->locale);
    if (!previous)
        return -errno;
    int n = snprintf(b->number, sizeof(b->number), "%.*Lf", (int)precision, number);
    (void)uselocale(previous);
    if (n < 0 || (size_t)n >= sizeof(b->number))
        return -EOVERFLOW;
    b->zeros = part->precision - precision;
    if (b->zeros && !precision)
        b->number[n++] = '.';
    b->fragment = (struct gb_bytes){(const uint8_t *)b->number, (uint32_t)n};
    return 0;
}
int gb_binding_progress(struct gb_binding *b)
{
    if (!b)
        return -EINVAL;
    if (b->phase == IDLE)
        return -EALREADY;
    uint32_t steps = binding_turn_steps, credit = binding_turn_bytes;
    int error = 0;
    while (steps && credit) {
        if (b->phase == RESOLVE) {
            if (b->index == b->cell_count) {
                b->phase = EMIT;
                b->index = 0;
                continue;
            }
            uint32_t i = b->index++, row, column;
            struct gb_binding_cell temporary;
            const struct gb_binding_cell *cell = cell_at(b, i, &temporary);
            struct gb_binding_source *source = &b->sources[cell->source];
            struct gb_model *model = source->model;
            b->values[i] = (struct gb_model_value){};
            --steps;
            if (!model)
                continue;
            bool current = b->prepared && (b->program.cells[i].flags & GB_BIND_CURRENT_ROW);
            if (current) {
                if (!source->current_row_known) {
                    error = gb_model_find_row(model, cell->row, &source->current_row);
                    if (error && error != -ENOENT)
                        break;
                    if (error == -ENOENT)
                        source->current_row = UINT32_MAX;
                    source->current_row_known = true;
                }
                row = source->current_row;
                error = row == UINT32_MAX ? -ENOENT : 0;
            } else {
                error = gb_model_find_row(model, cell->row, &row);
            }
            if (!error)
                error = gb_model_find_column(model, cell->column, &column);
            if (error == -ENOENT) {
                error = 0;
                continue;
            }
            if (!error)
                error = gb_model_get(model, row, column, &b->values[i]);
            if (error < 0)
                break;
        } else if (b->phase == EMIT) {
            if (b->fragment.length == b->position && !b->zeros && !b->suffix) {
                if (b->index == b->part_count) {
                    if (!b->different && (!b->current || b->current->length != b->length)) {
                        b->different = true;
                        b->phase = COPY_PREFIX;
                        continue;
                    }
                    b->phase = COMPARE;
                    continue;
                }
                --steps;
                struct gb_binding_part temporary;
                error = format(b, part_at(b, b->index++, &temporary));
                if (error < 0)
                    break;
                /* The last formatted part establishes the complete output
                 * length before its bytes are touched. Size changes need no
                 * content comparison; retain only the already matched prefix. */
                uint64_t final_size = (uint64_t)b->length + b->fragment.length + b->zeros +
                                      (b->suffix ? strlen(b->suffix) : 0);
                if (!b->different && b->index == b->part_count && b->current &&
                    final_size != b->current->length) {
                    b->different = true;
                    b->phase = COPY_PREFIX;
                    continue;
                }
            }
            uint32_t length = b->fragment.length - b->position;
            bool zero = !length && b->zeros;
            if (zero)
                length = b->zeros;
            if (!length && b->suffix) {
                b->fragment =
                    (struct gb_bytes){(const uint8_t *)b->suffix, (uint32_t)strlen(b->suffix)};
                b->suffix = nullptr;
                b->position = 0;
                length = b->fragment.length;
            }
            if (length > b->quota - b->length) {
                error = -EMSGSIZE;
                break;
            }
            uint32_t n = length < credit ? length : credit;
            if (n) {
                if (!b->different) {
                    uint32_t at = b->length;
                    bool equal =
                        b->current && at <= b->current->length && n <= b->current->length - at;
                    if (equal && zero) {
                        for (uint32_t i = 0; i < n; ++i)
                            if (b->current->bytes[at + i] != '0') {
                                equal = false;
                                break;
                            }
                    } else if (equal)
                        equal = !memcmp(b->current->bytes + at, b->fragment.data + b->position, n);
                    if (!equal) {
                        credit -= n;
                        b->different = true;
                        b->phase = COPY_PREFIX;
                        continue;
                    }
                }
                if (b->different) {
                    error = scratch_reserve(b, b->length + n);
                    if (error)
                        break;
                    uint8_t *destination = b->scratch->bytes + b->length;
                    if (zero)
                        memset(destination, '0', n);
                    else
                        memcpy(destination, b->fragment.data + b->position, n);
                }
                if (zero)
                    b->zeros -= n;
                else
                    b->position += n;
                b->length += n;
                credit -= n;
            }
        } else if (b->phase == COPY_PREFIX) {
            uint32_t n = b->length - b->compared;
            if (n > credit)
                n = credit;
            if (n) {
                error = scratch_reserve(b, b->compared + n);
                if (error)
                    break;
                memcpy(b->scratch->bytes + b->compared, b->current->bytes + b->compared, n);
                b->compared += n;
                credit -= n;
            }
            if (b->compared == b->length)
                b->phase = EMIT;
        } else {
            bool changed = b->different;
            b->compared = b->length;
            if (changed) {
                uint64_t revision = b->current ? b->current->revision : 0;
                if (revision == UINT64_MAX) {
                    error = -EOVERFLOW;
                    break;
                }
                error = scratch_reserve(b, b->length);
                if (error)
                    break;
                b->scratch->length = b->length;
                b->scratch->revision = revision + 1;
                struct gb_text_snapshot *old = b->current;
                b->current = b->scratch;
                b->scratch = !b->executor && old && old->references == 1 && old->budget == b->budget
                                 ? old
                                 : nullptr;
                if (old != b->scratch)
                    gb_text_snapshot_release(old);
                b->phase = IDLE;
                b->resolved = true;
                return 2;
            }
            if (b->compared == b->length) {
                b->phase = IDLE;
                b->resolved = true;
                if (b->executor) {
                    gb_text_snapshot_release(b->scratch);
                    b->scratch = nullptr;
                }
                return 1;
            }
        }
    }
    if (error) {
        b->phase = IDLE;
        if (b->executor) {
            gb_text_snapshot_release(b->scratch);
            b->scratch = nullptr;
        }
    }
    return error;
}
int gb_binding_executor_u64(const struct gb_binding *b, uint32_t cell, uint64_t *value)
{
    if (!b || !b->executor || !b->resolved || cell >= b->cell_count || !value)
        return -EINVAL;
    const struct gb_model_value *v = &b->values[cell];
    if (b->sources[b->program.cells[cell].source].stale || !v->present || v->kind != GB_VALUE_U64)
        return 0;
    *value = v->integer;
    return 1;
}
