#ifndef GAYBAR_MODEL_MODEL_H
#define GAYBAR_MODEL_MODEL_H

#include "protocol/value.h"

struct gb_model;
struct gb_model_value {
    enum gb_value_kind kind;
    bool present;
    union {
        uint64_t integer;
        double real;
        bool boolean;
        struct gb_bytes text;
        uint32_t image; /* Model-local index; resolve with gb_model_image(). */
    };
};
struct gb_pixel_asset;
struct gb_model_image_scope {
    uint64_t capability;
    uint32_t first, count, origin;
    const uint8_t *resources; /* Immutable LE u64 handles at resource_stride. */
    uint32_t resource_stride, resource_origin;
};
uint32_t gb_model_image_count(const struct gb_model *model);
uint32_t gb_model_image_groups(const struct gb_model *model);
/* Context-independent catalog, established by preparation. No authority is
 * inferred from the model's source lineage or from a numeric handle alone. */
int gb_model_image_group_at(const struct gb_model *model, uint32_t group,
                            struct gb_model_image_scope *scope);
int gb_model_image_key(const struct gb_model *model, uint32_t index, uint64_t *capability,
                       uint64_t *resource);
/* Constant-work handle access for consumers already walking an explicit group. */
int gb_model_image_resource(const struct gb_model *model, uint32_t index, uint64_t *resource);
int gb_model_image_origin(const struct gb_model *model, uint32_t index, uint32_t *offset);
/* Binding owns a sequential prefix of the flattened catalog. Only a private
 * uniquely held model can be bound. Each successful call takes one asset
 * reference; failure takes none. Release callback remains valid through the
 * model's last reference and is identical for every asset in this model. It
 * must not reenter the model being released. */
int gb_model_bind_image(struct gb_model *model, uint32_t index, struct gb_pixel_asset *asset,
                        void (*release)(struct gb_pixel_asset *));
/* Borrow from a completely bound model; EAGAIN exposes no partial binding.
 * This does not acquire another image reference. Retain the model while using
 * the asset, or acquire an independent image reference before releasing it. */
int gb_model_image(const struct gb_model *model, uint32_t index, struct gb_pixel_asset **asset);
struct gb_model_error {
    int error;
    uint32_t offset;
};
bool gb_model_identifier(struct gb_bytes name);
size_t gb_model_allocation(const struct gb_model *model);

/* Preparation privately copies the image and exports complete row/schema/value
 * invariants. On failure *out is null and an existing model is untouched.
 * The caller lends stable bytes for the complete call; successful preparation
 * retains no pointer into that input. Reference ownership stays on the native
 * broker's one thread. */
[[nodiscard]] int gb_model_prepare(struct gb_model **out, const void *bytes, uint32_t length,
                                   struct gb_model_error *error);
[[nodiscard]] int gb_model_prepare_bounded(struct gb_model **out, const void *bytes,
                                           uint32_t length, size_t allocation_limit,
                                           struct gb_model_error *error);
void gb_model_acquire(struct gb_model *model);
void gb_model_release(struct gb_model *model);
uint32_t gb_model_rows(const struct gb_model *model);
uint32_t gb_model_columns(const struct gb_model *model);
uint64_t gb_model_observed(const struct gb_model *model);
uint64_t gb_model_source(const struct gb_model *model);
bool gb_model_rows_indexed(const struct gb_model *model);
uint64_t gb_model_row_id(const struct gb_model *model, uint32_t row);
[[nodiscard]] int gb_model_find_row(const struct gb_model *model, uint64_t id, uint32_t *row);
[[nodiscard]] int gb_model_find_column(const struct gb_model *model, struct gb_bytes name,
                                       uint32_t *column);
[[nodiscard]] int gb_model_column(const struct gb_model *model, uint32_t index,
                                  struct gb_column_spec *spec);
[[nodiscard]] int gb_model_get(const struct gb_model *model, uint32_t row, uint32_t column,
                               struct gb_model_value *value);
/* Same normalized schema even when the producer changes its wire order. */
bool gb_model_same_schema(const struct gb_model *a, const struct gb_model *b);

/* A view/history consumer supplies its actual previous snapshot. Sorted model
 * IDs make membership matching a forward merge, without rebuilding an index.
 * Removed IDs retain their old source identity; source replacement resets all. */
struct gb_model_row_changes {
    struct gb_model *before, *after;
    uint32_t old_row, new_row;
    bool reset;
};
struct gb_model_row_change {
    uint64_t source, id;
    uint32_t row;
    bool added;
};
void gb_model_changes_begin(struct gb_model_row_changes *changes, struct gb_model *before,
                            struct gb_model *after);
bool gb_model_changes_next(struct gb_model_row_changes *changes,
                           struct gb_model_row_change *change);
void gb_model_changes_end(struct gb_model_row_changes *changes);

#endif
