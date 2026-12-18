#ifndef GAYBAR_MODULE_MODEL_WRITER_H
#define GAYBAR_MODULE_MODEL_WRITER_H
#include "protocol/value.h"

struct gb_write_column {
    uint32_t offset, null_bit;
    enum gb_value_kind kind;
};
struct gb_model_writer {
    uint8_t *ids, *validity, *values, *text;
    struct gb_write_column *fields;
    uint32_t rows, columns, stride, validity_stride, text_capacity, text_used, image_count;
};
/* The indexed form appends four bytes per row. Write its ordinary model prefix
 * using the normal writer, then initialize the rank plane and fill it in full. */
int gb_model_dense_size(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                        uint32_t text_bytes, uint32_t *length);
int gb_model_write_begin_dense(struct gb_model_writer *writer, void *bytes, uint32_t length,
                               const struct gb_column_spec *spec, struct gb_write_column *fields,
                               uint32_t columns, uint32_t rows, uint32_t text_bytes,
                               uint64_t observed_ns, uint64_t source);
int gb_model_indexed_size(uint32_t prefix, uint32_t rows, uint32_t *length);
uint8_t *gb_model_write_rank_plane(uint8_t *bytes, uint32_t prefix);
[[nodiscard]] int gb_model_size(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                                uint32_t text_bytes, uint32_t *length);
/* Groups are unique by capability and contain unique nonzero resource handles.
 * Catalogs are independent of row order; cells use flattened group indexes.
 * Source arrays/specification and destination storage must be disjoint. */
int gb_model_size_images(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                         uint32_t text_bytes, const struct gb_model_image_group *groups,
                         uint32_t group_count, uint32_t *length);
/* A complete zero/default model is initialized. Nullable cells start absent.
 * Caller supplies strictly increasing IDs and sets every non-default value. */
[[nodiscard]] int gb_model_write_begin(struct gb_model_writer *writer, void *bytes, uint32_t length,
                                       const struct gb_column_spec *spec,
                                       struct gb_write_column *fields, uint32_t columns,
                                       uint32_t rows, uint32_t text_bytes, uint64_t observed_ns,
                                       uint64_t source);
int gb_model_write_begin_images(struct gb_model_writer *writer, void *bytes, uint32_t length,
                                const struct gb_column_spec *spec, struct gb_write_column *fields,
                                uint32_t columns, uint32_t rows, uint32_t text_bytes,
                                const struct gb_model_image_group *groups, uint32_t group_count,
                                uint64_t observed_ns, uint64_t source);
[[nodiscard]] int gb_model_write_id(struct gb_model_writer *writer, uint32_t row, uint64_t id);
[[nodiscard]] int gb_model_write_u64(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                                     uint64_t value);
[[nodiscard]] int gb_model_write_f64(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                                     double value);
[[nodiscard]] int gb_model_write_bool(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                                      bool value);
[[nodiscard]] /* Preload an immutable UTF-8 pool, then alias already written slices by byte range.
               */
              int
              gb_model_write_text_pool(struct gb_model_writer *writer, struct gb_bytes text);
int gb_model_write_text_at(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                           uint32_t offset, uint32_t length);
int gb_model_write_text(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                        struct gb_bytes value);
int gb_model_write_image(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                         uint32_t resource_index);
#endif
