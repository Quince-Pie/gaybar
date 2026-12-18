#include "model_writer.h"
#include "protocol/error.h"
#include "worker/wire.h"

#include <stdckdint.h>
#include <string.h>

int gb_model_indexed_size(uint32_t prefix, uint32_t rows, uint32_t *length)
{
    if (!length)
        return -GB_EINVAL;
    uint32_t extra;
    return ckd_mul(&extra, rows, 4u) || ckd_add(length, prefix, extra) ? -GB_EOVERFLOW : 0;
}
uint8_t *gb_model_write_rank_plane(uint8_t *bytes, uint32_t prefix)
{
    gb_put_u32(bytes, GB_MODEL_INDEXED_MAGIC);
    return bytes + prefix;
}

static int shape(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                 uint32_t text_bytes, const struct gb_model_image_group *groups,
                 uint32_t group_count, uint32_t *length, uint32_t *schema, uint32_t *stride,
                 uint32_t *validity, uint32_t *images, bool dense)
{
    if ((columns && !spec) || (group_count && !groups))
        return -GB_EINVAL;
    uint32_t image_count = 0;
    for (uint32_t i = 0; i < group_count; ++i) {
        if (!groups[i].capability || !groups[i].count || !groups[i].resources)
            return -GB_EINVAL;
        if (ckd_add(&image_count, image_count, groups[i].count))
            return -GB_EOVERFLOW;
    }
    uint32_t total = GB_MODEL_HEADER, row_size = 0, nulls = 0;
    for (uint32_t i = 0; i < columns; ++i) {
        if (!spec[i].name.length || !spec[i].name.data ||
            (spec[i].unit.length && !spec[i].unit.data) ||
            !(dense ? gb_wire_value_size(spec[i].kind) : gb_value_size(spec[i].kind)) ||
            (spec[i].kind == GB_VALUE_IMAGE && !spec[i].nullable && rows && !image_count))
            return -GB_EINVAL;
        if (ckd_add(&total, total, GB_COLUMN_HEADER) ||
            ckd_add(&total, total, spec[i].name.length) ||
            ckd_add(&total, total, spec[i].unit.length) ||
            ckd_add(&row_size, row_size, gb_wire_value_size(spec[i].kind)))
            return -GB_EOVERFLOW;
        nulls += spec[i].nullable;
    }
    uint64_t catalog_bytes = gb_model_image_catalog_bytes(group_count, image_count);
    if (catalog_bytes > UINT32_MAX || ckd_add(&total, total, (uint32_t)catalog_bytes))
        return -GB_EOVERFLOW;
    *schema = total;
    *images = image_count;
    *stride = row_size;
    *validity = nulls / 8 + !!(nulls % 8);
    uint32_t record_size, records;
    if (ckd_add(&record_size, row_size, *validity) ||
        ckd_add(&record_size, record_size, dense ? 0u : 8u) ||
        ckd_mul(&records, rows, record_size) || ckd_add(&total, total, records) ||
        ckd_add(&total, total, text_bytes))
        return -GB_EOVERFLOW;
    *length = total;
    return 0;
}
int gb_model_size(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                  uint32_t text_bytes, uint32_t *length)
{
    return gb_model_size_images(spec, columns, rows, text_bytes, nullptr, 0, length);
}
int gb_model_size_images(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                         uint32_t text_bytes, const struct gb_model_image_group *groups,
                         uint32_t group_count, uint32_t *length)
{
    if (!length)
        return -GB_EINVAL;
    uint32_t schema, stride, validity, images;
    return shape(spec, columns, rows, text_bytes, groups, group_count, length, &schema, &stride,
                 &validity, &images, false);
}
int gb_model_write_begin(struct gb_model_writer *writer, void *bytes, uint32_t length,
                         const struct gb_column_spec *spec, struct gb_write_column *fields,
                         uint32_t columns, uint32_t rows, uint32_t text_bytes, uint64_t observed_ns,
                         uint64_t source)
{
    return gb_model_write_begin_images(writer, bytes, length, spec, fields, columns, rows,
                                       text_bytes, nullptr, 0, observed_ns, source);
}
static int write_begin(struct gb_model_writer *writer, void *bytes, uint32_t length,
                       const struct gb_column_spec *spec, struct gb_write_column *fields,
                       uint32_t columns, uint32_t rows, uint32_t text_bytes,
                       const struct gb_model_image_group *groups, uint32_t group_count,
                       uint64_t observed_ns, uint64_t source, bool dense)
{
    if (!writer || !bytes || (columns && !fields))
        return -GB_EINVAL;
    uint32_t needed, schema, stride, validity, images;
    int result = shape(spec, columns, rows, text_bytes, groups, group_count, &needed, &schema,
                       &stride, &validity, &images, dense);
    if (result < 0)
        return result;
    if (needed != length)
        return -GB_EMSGSIZE;
    for (uint32_t i = 0; i < group_count; ++i)
        for (uint32_t j = 0; j < groups[i].count; ++j)
            if (!groups[i].resources[j])
                return -GB_EINVAL;
    uint8_t *p = bytes;
    memset(p, 0, length);
    gb_put_u32(p, dense ? GB_MODEL_DENSE_MAGIC : GB_MODEL_MAGIC);
    gb_put_u32(p + 4, columns);
    gb_put_u32(p + 8, rows);
    gb_put_u64(p + 12, observed_ns);
    gb_put_u64(p + 20, source);
    gb_put_u32(p + 28, text_bytes);
    gb_put_u32(p + 32, group_count);
    gb_put_u32(p + 36, images);
    uint32_t position = GB_MODEL_HEADER, offset = 0, null_bit = 0;
    for (uint32_t i = 0; i < columns; ++i) {
        gb_put_u32(p + position, spec[i].name.length);
        gb_put_u32(p + position + 4, spec[i].unit.length);
        p[position + 8] = (uint8_t)spec[i].kind;
        p[position + 9] = spec[i].nullable;
        position += GB_COLUMN_HEADER;
        memcpy(p + position, spec[i].name.data, spec[i].name.length);
        position += spec[i].name.length;
        if (spec[i].unit.length)
            memcpy(p + position, spec[i].unit.data, spec[i].unit.length);
        position += spec[i].unit.length;
        fields[i] = (struct gb_write_column){offset, spec[i].nullable ? null_bit++ : UINT32_MAX,
                                             spec[i].kind};
        offset += gb_wire_value_size(spec[i].kind);
    }
    bool grouped = gb_model_grouped_images(group_count, images);
    uint32_t resource_position = position + (grouped ? group_count * GB_MODEL_IMAGE_GROUP : 0);
    for (uint32_t i = 0; i < group_count; ++i) {
        const struct gb_model_image_group *group = &groups[i];
        uint8_t *g = grouped ? p + position + (size_t)i * GB_MODEL_IMAGE_GROUP : nullptr;
        if (grouped) {
            gb_put_u64(g, group->capability);
            gb_put_u32(g + 8, group->count);
        }
        bool sorted = true;
        for (uint32_t j = 0; j < group->count; ++j) {
            sorted &= !j || group->resources[j - 1] < group->resources[j];
            if (!grouped) {
                gb_put_u64(p + resource_position, group->capability);
                resource_position += 8;
            }
            gb_put_u64(p + resource_position, group->resources[j]);
            resource_position += 8;
        }
        if (grouped)
            gb_put_u32(g + 12, sorted ? GB_MODEL_IMAGE_SORTED : 0);
    }
    *writer = (struct gb_model_writer){.ids = p + schema,
                                       .fields = fields,
                                       .rows = rows,
                                       .columns = columns,
                                       .stride = stride,
                                       .validity_stride = validity,
                                       .text_capacity = text_bytes,
                                       .image_count = images};
    writer->validity = writer->ids + (dense ? 0 : (size_t)rows * 8);
    writer->values = writer->validity + (size_t)rows * validity;
    writer->text = writer->values + (size_t)rows * stride;
    return 0;
}
int gb_model_write_begin_images(struct gb_model_writer *writer, void *bytes, uint32_t length,
                                const struct gb_column_spec *spec, struct gb_write_column *fields,
                                uint32_t columns, uint32_t rows, uint32_t text_bytes,
                                const struct gb_model_image_group *groups, uint32_t group_count,
                                uint64_t observed_ns, uint64_t source)
{
    return write_begin(writer, bytes, length, spec, fields, columns, rows, text_bytes, groups,
                       group_count, observed_ns, source, false);
}
int gb_model_dense_size(const struct gb_column_spec *spec, uint32_t columns, uint32_t rows,
                        uint32_t text_bytes, uint32_t *length)
{
    uint32_t schema, stride, validity, images;
    if (!length)
        return -GB_EINVAL;
    return shape(spec, columns, rows, text_bytes, nullptr, 0, length, &schema, &stride, &validity,
                 &images, true);
}
int gb_model_write_begin_dense(struct gb_model_writer *writer, void *bytes, uint32_t length,
                               const struct gb_column_spec *spec, struct gb_write_column *fields,
                               uint32_t columns, uint32_t rows, uint32_t text_bytes,
                               uint64_t observed_ns, uint64_t source)
{
    return write_begin(writer, bytes, length, spec, fields, columns, rows, text_bytes, nullptr, 0,
                       observed_ns, source, true);
}
static uint8_t *cell(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                     enum gb_value_kind kind)
{
    if (!writer || row >= writer->rows || column >= writer->columns ||
        gb_wire_value_kind(writer->fields[column].kind) != kind)
        return nullptr;
    return writer->values + (size_t)row * writer->stride + writer->fields[column].offset;
}
static void mark(struct gb_model_writer *writer, uint32_t row, uint32_t column)
{
    uint32_t bit = writer->fields[column].null_bit;
    if (bit != UINT32_MAX)
        writer->validity[(size_t)row * writer->validity_stride + bit / 8] |=
            (uint8_t)(1u << (bit % 8));
}
int gb_model_write_id(struct gb_model_writer *writer, uint32_t row, uint64_t id)
{
    if (!writer || row >= writer->rows)
        return -GB_EINVAL;
    if (writer->validity == writer->ids)
        return row == id ? 0 : -GB_EINVAL;
    gb_put_u64(writer->ids + (size_t)row * 8, id);
    return 0;
}
int gb_model_write_u64(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                       uint64_t value)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_U64);
    if (!p)
        return -GB_EINVAL;
    enum gb_value_kind storage = writer->fields[column].kind;
    if (storage == GB_WIRE_U16) {
        if (value > UINT16_MAX)
            return -GB_ERANGE;
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
    } else if (storage == GB_WIRE_U32) {
        if (value > UINT32_MAX)
            return -GB_ERANGE;
        gb_put_u32(p, (uint32_t)value);
    } else
        gb_put_u64(p, value);
    mark(writer, row, column);
    return 0;
}
int gb_model_write_f64(struct gb_model_writer *writer, uint32_t row, uint32_t column, double value)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_F64);
    if (!p)
        return -GB_EINVAL;
    uint64_t bits;
    memcpy(&bits, &value, 8);
    gb_put_u64(p, bits);
    mark(writer, row, column);
    return 0;
}
int gb_model_write_bool(struct gb_model_writer *writer, uint32_t row, uint32_t column, bool value)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_BOOL);
    if (!p)
        return -GB_EINVAL;
    *p = value;
    mark(writer, row, column);
    return 0;
}
int gb_model_write_text_pool(struct gb_model_writer *writer, struct gb_bytes text)
{
    if (!writer || writer->text_used || text.length > writer->text_capacity ||
        (text.length && !text.data))
        return -GB_EINVAL;
    if (text.length)
        memcpy(writer->text, text.data, text.length);
    writer->text_used = text.length;
    return 0;
}
int gb_model_write_text_at(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                           uint32_t offset, uint32_t length)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_TEXT);
    if (!p || writer->fields[column].kind != GB_VALUE_TEXT || offset > writer->text_used ||
        length > writer->text_used - offset)
        return -GB_EINVAL;
    gb_put_u32(p, offset);
    gb_put_u32(p + 4, length);
    mark(writer, row, column);
    return 0;
}
int gb_model_write_text(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                        struct gb_bytes value)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_TEXT);
    if (!p || (value.length && !value.data))
        return -GB_EINVAL;
    if ((unsigned)writer->fields[column].kind > GB_WIRE_FIXED_BASE) {
        if (value.length != gb_wire_value_size(writer->fields[column].kind))
            return -GB_EINVAL;
        memcpy(p, value.data, value.length);
        mark(writer, row, column);
        return 0;
    }
    if (value.length > writer->text_capacity - writer->text_used)
        return -GB_EMSGSIZE;
    gb_put_u32(p, writer->text_used);
    gb_put_u32(p + 4, value.length);
    if (value.length)
        memcpy(writer->text + writer->text_used, value.data, value.length);
    writer->text_used += value.length;
    mark(writer, row, column);
    return 0;
}
int gb_model_write_image(struct gb_model_writer *writer, uint32_t row, uint32_t column,
                         uint32_t index)
{
    uint8_t *p = cell(writer, row, column, GB_VALUE_IMAGE);
    if (!p || index >= writer->image_count)
        return -GB_EINVAL;
    gb_put_u32(p, index);
    mark(writer, row, column);
    return 0;
}
