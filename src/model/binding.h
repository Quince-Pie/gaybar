#ifndef GAYBAR_MODEL_BINDING_H
#define GAYBAR_MODEL_BINDING_H
#include "model.h"

struct gb_binding;
struct gb_text_snapshot;
struct gb_text_budget;
/* Owner-thread shared accounting for current/candidate/external text snapshots.
 * Allocator bookkeeping and borrowed model data are outside this byte limit. */
int gb_text_budget_create(struct gb_text_budget **out, size_t bytes);
void gb_text_budget_release(struct gb_text_budget *budget);
size_t gb_text_budget_used(const struct gb_text_budget *budget);
struct gb_binding_cell {
    uint64_t row;
    uint32_t source;
    struct gb_bytes column;
};
struct gb_binding_source {
    struct gb_model *model;
    bool stale;
    bool current_row_known;
    uint32_t current_row;
};
static_assert(sizeof(struct gb_binding_source) == 16);
enum gb_binding_format {
    GB_BIND_LITERAL,
    GB_BIND_VALUE,
    GB_BIND_PERCENT,
    GB_BIND_IEC,
    GB_BIND_STALE
};
struct gb_binding_part {
    enum gb_binding_format format;
    union {
        uint32_t cell, source;
    };
    uint32_t precision;
    /* Literal, placeholder for missing/null/type-incompatible values, or a
     * suffix emitted only when STALE's selected source is stale. */
    struct gb_bytes text;
};
/* Compile owns copies. Explicit source/cell indices allow a configuration
 * compiler to share lookups without repeating names for every appearance.
 * output_bytes is an admission quota, never a truncation policy. VALUE preserves
 * exact u64, bool and text; floating values use fixed precision. PERCENT accepts
 * f64 ratios without clamping; IEC accepts u64 bytes. Precision has no artificial
 * cap: exact binary tails are zero-extended under the output quota. Numeric
 * punctuation is C locale; libc's current floating rounding mode applies. */
[[nodiscard]] int gb_binding_create(struct gb_binding **out, uint32_t sources,
                                    const struct gb_binding_cell *cells, uint32_t cell_count,
                                    const struct gb_binding_part *parts, uint32_t part_count,
                                    uint32_t output_bytes);
/* Capture a coherent set of immutable model references. Null means unavailable.
 * Model refs survive until the next begin or destruction; no caller borrow.
 * Optional current-row ordinals apply only to prepared CURRENT_ROW cells.
 * begin validates their range and exact row ID before changing any state.
 * Without a hint, a current row is resolved at most once per source/evaluation. */
[[nodiscard]] int gb_binding_begin(struct gb_binding *binding,
                                   const struct gb_binding_source *sources, uint32_t count);
/* Bounded cell/part and byte work. 0 = suspended, 1 = unchanged, 2 = published,
 * negative = failed candidate (last good snapshot remains). No other call may
 * mutate this owner-thread object during progress. Compile, begin, allocation,
 * lookup and final mapping reclamation are not hard real-time operations. */
[[nodiscard]] int gb_binding_progress(struct gb_binding *binding);
bool gb_binding_busy(const struct gb_binding *binding);
/* Acquires current immutable snapshot, or null before the first publication. */
struct gb_text_snapshot *gb_binding_snapshot(struct gb_binding *binding);
void gb_text_snapshot_acquire(struct gb_text_snapshot *snapshot);
void gb_text_snapshot_release(struct gb_text_snapshot *snapshot);
struct gb_bytes gb_text_snapshot_bytes(const struct gb_text_snapshot *snapshot);
uint64_t gb_text_snapshot_revision(const struct gb_text_snapshot *snapshot);
size_t gb_text_snapshot_allocation(const struct gb_text_snapshot *snapshot);
void gb_binding_destroy(struct gb_binding **binding);
void gb_binding_set_turn_budget_for_test(uint32_t steps, uint32_t bytes);
#endif
