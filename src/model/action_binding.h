#ifndef GAYBAR_MODEL_ACTION_BINDING_H
#define GAYBAR_MODEL_ACTION_BINDING_H
#include "config/schema.h"
#include "protocol/action.h"

struct gb_action_builder;
struct gb_action_image;
/* Coordinates are finite f64; value may be i64 (wheel units) or f64 (continuous axes).
 * Text is UTF-8. Other fields are u64.
 * Absent fields fail only when the compiled action consumes them. */
struct gb_action_event_value {
    uint64_t bits;
    enum gb_config_kind kind;
    bool present;
};
struct gb_action_events {
    struct gb_action_event_value values[GB_EVENT_FIELDS];
    struct gb_bytes text;
};
struct gb_action_build_error {
    int error;
    uint32_t argument, source, start, end;
};
/* One native owner thread. The budget charges builder, retained workspace and
 * all images sharing this owner, including images held after builder destroy.
 * Model/declaration owners, allocator internals and transient realloc copies
 * are excluded. No fixed template depth or node limit. */
int gb_action_builder_create(struct gb_action_builder **out, size_t budget);
/* Captures model references and used event values; no caller buffer is lent.
 * Declaration/model snapshots must remain coherent during this call. A busy
 * builder returns EBUSY. Failure borrows nothing and leaves it idle. */
int gb_action_builder_begin(struct gb_action_builder *builder, struct gb_declarations *declarations,
                            uint32_t action, const struct gb_binding_source *sources,
                            uint32_t count, bool has_row, uint64_t row,
                            const struct gb_action_events *events, uint32_t image_limit);
/* 0 suspended, 1 complete, negative failed candidate. Steps bound dynamic
 * resolution and encoded nodes; bytes bound variable-name/key/text copying.
 * Allocation, lookup and reference capture/reclamation are not hard real time. */
int gb_action_builder_progress(struct gb_action_builder *builder, uint32_t steps, uint32_t bytes);
bool gb_action_builder_busy(const struct gb_action_builder *builder);
/* One transfer of a complete image: 1 success, 0 unavailable, negative error. */
int gb_action_builder_take(struct gb_action_builder *builder, struct gb_action_image **image);
struct gb_action_build_error gb_action_builder_error(const struct gb_action_builder *builder);
void gb_action_builder_cancel(struct gb_action_builder *builder);
void gb_action_builder_destroy(struct gb_action_builder **builder);
size_t gb_action_builder_allocation(const struct gb_action_builder *builder);
void gb_action_image_acquire(struct gb_action_image *image);
void gb_action_image_release(struct gb_action_image *image);
const struct gb_action *gb_action_image_view(const struct gb_action_image *image);
#endif
