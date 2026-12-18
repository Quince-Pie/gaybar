#ifndef GAYBAR_MODEL_BINDING_PROGRAM_H
#define GAYBAR_MODEL_BINDING_PROGRAM_H
#include "binding.h"
enum : uint32_t { GB_BIND_CURRENT_ROW = 1 };
/* Native, pointer-free prepared operations. Strings are offsets into one
 * immutable UTF-8 arena; cell/source operands are local to this program. */
struct gb_binding_code_cell {
    uint64_t row;
    uint32_t source, column, column_length, flags;
};
struct gb_binding_code_part {
    enum gb_binding_format format;
    uint32_t operand, precision, text, text_length;
};
static_assert(sizeof(struct gb_binding_code_cell) == 24);
static_assert(sizeof(struct gb_binding_code_part) == 20);
struct gb_binding_program {
    const struct gb_binding_code_cell *cells;
    const struct gb_binding_code_part *parts;
    struct gb_bytes strings;
    uint32_t source_count, cell_count, part_count;
    bool requires_row;
};
/* A successful executor evaluation retains its resolved operands until the
 * next accepted begin or cancel. A missing, stale or other-kind cell has no
 * unsigned value. Only scalars escape the executor's borrow. */
int gb_binding_executor_u64(const struct gb_binding *binding, uint32_t cell, uint64_t *value);
/* Trusted native producer boundary, not validation for plugin bytes. The
 * producer has established valid UTF-8/spans, identifiers, operand bounds,
 * formats, and the exact requires_row fact. Borrows the immutable program's
 * arrays/strings until destruction; the descriptor itself is copied. No program
 * copying, name parsing or repeated Unicode validation occurs per instance.
 * Execution state and retained model/snapshot references are privately owned. */
[[nodiscard]] int gb_binding_from_prepared(struct gb_binding **out,
                                           const struct gb_binding_program *program, bool has_row,
                                           uint64_t row, uint32_t output_bytes);
/* One reusable evaluator for many prepared programs/rows. previous is the
 * output of this exact logical text instance, not the evaluator's last row.
 * Successful begin acquires previous and model refs. Failed admission preserves
 * all evaluator state. Programs remain borrowed until the next successful begin
 * or destruction. Output snapshots remain independently immutable. */
int gb_binding_executor_create(struct gb_binding **out, uint32_t output_bytes,
                               struct gb_text_budget *budget);
void gb_binding_executor_cancel(struct gb_binding *binding);
int gb_binding_executor_size(uint32_t sources, uint32_t cells, size_t *bytes);
int gb_binding_executor_reserve(struct gb_binding *binding, uint32_t sources, uint32_t cells);
int gb_binding_executor_begin(struct gb_binding *binding, const struct gb_binding_program *program,
                              bool has_row, uint64_t row, const struct gb_binding_source *sources,
                              uint32_t count, struct gb_text_snapshot *previous);
#endif
