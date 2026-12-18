#include "model.h"
#include "image.h"
#include "image_keys.h"
#include "text.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static_assert(sizeof(double) == 8 && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024);
struct value_check {
    uint32_t offset, type;
};
enum : uint32_t { TYPE_SHIFT = 29, NULL_MASK = (UINT32_C(1) << TYPE_SHIFT) - 1 };
enum : uint32_t { IMAGE_SINGLETONS = UINT32_C(1) << 31 };
/* Even the shortest wire column consumes ten header bytes and a nonempty
 * name. Its nullable index therefore fits 29 bits over the entire u32 format;
 * the three high bits hold the four value kinds without narrowing the ABI. */
static_assert((UINT32_MAX - GB_MODEL_HEADER) / GB_COLUMN_HEADER < NULL_MASK);
static_assert(sizeof(struct value_check) == 8);
struct gb_model {
    uint64_t references;
    size_t allocation, mapping_bytes;
    uint32_t rows, columns, stride, validity_stride;
    const uint8_t *ids, *validity, *values, *text, *wire, *fields, *rank;
};
struct model_image_bindings {
    void (*release)(struct gb_pixel_asset *);
    uint32_t bound;
    struct gb_pixel_asset *assets[];
};
static_assert(sizeof(struct gb_model) % 8 == 0);

static int fail(struct gb_model_error *error, int code, uint32_t offset)
{
    *error = (struct gb_model_error){code, offset};
    return code;
}

/* Strict UTF-8 scalar validation: no overlong forms, surrogates or values above
 * U+10FFFF. Names/units are identifiers and therefore also reject embedded NUL. */
static bool utf8(const uint8_t *p, uint32_t length, bool identifier)
{
    return !(identifier && memchr(p, 0, length)) && gb_utf8_valid(p, length);
}
bool gb_model_identifier(struct gb_bytes name)
{
    return name.length && name.data && utf8(name.data, name.length, true);
}
size_t gb_model_allocation(const struct gb_model *model)
{
    return model->allocation;
}

static int bytes_compare(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t length = a.length < b.length ? a.length : b.length;
    int order = length ? memcmp(a.data, b.data, length) : 0;
    return order ? order : (a.length > b.length) - (a.length < b.length);
}
static uint32_t column_name_length(const uint8_t *wire, const uint8_t *field)
{
    (void)wire;
    return gb_get_u32(field + 12);
}
static uint32_t column_unit_length(const uint8_t *wire, const uint8_t *field)
{
    (void)wire;
    return gb_get_u32(field + 16);
}
static const uint8_t *field_at(const struct gb_model *model, uint32_t index)
{
    return model->fields + (size_t)index * GB_MODEL_FIELD_BYTES;
}
static struct gb_bytes column_name(const uint8_t *wire, const uint8_t *field)
{
    return (struct gb_bytes){wire + gb_get_u32(field + 8) + GB_COLUMN_HEADER,
                             column_name_length(wire, field)};
}
static int column_compare(const void *a, const void *b, void *wire)
{
    return bytes_compare(column_name(wire, a), column_name(wire, b));
}
static struct gb_column_spec column_spec(const struct gb_model *model, uint32_t index)
{
    const uint8_t *field = field_at(model, index);
    struct gb_bytes name = column_name(model->wire, field);
    uint32_t type = gb_get_u32(field + 4);
    return (struct gb_column_spec){
        .name = name,
        .unit = {name.data + name.length, column_unit_length(model->wire, field)},
        .kind = (enum gb_value_kind)(type >> TYPE_SHIFT),
        .nullable = (type & NULL_MASK) != 0};
}
static bool present(const struct gb_model *model, uint32_t row, uint32_t type)
{
    uint32_t bit = type & NULL_MASK;
    return !bit || (model->validity[(size_t)row * model->validity_stride + (bit - 1) / 8] &
                    (1u << ((bit - 1) % 8)));
}

static size_t image_binding_bytes(uint32_t images)
{
    return images ? sizeof(struct model_image_bindings) +
                        (size_t)images * sizeof(struct gb_pixel_asset *)
                  : 0;
}
static struct model_image_bindings *image_bindings(const struct gb_model *model)
{
    return (void *)(model + 1);
}
static uint32_t group_first(const struct gb_model *model, uint32_t group)
{
    if (gb_model_image_groups(model) == gb_model_image_count(model))
        return group;
    return group ? gb_get_u32(model->fields + (size_t)model->columns * GB_MODEL_FIELD_BYTES +
                              (size_t)(group - 1) * 4)
                 : 0;
}
static int sizes(uint32_t columns, uint32_t length, uint32_t groups, uint32_t images,
                 bool singletons, size_t *wire_offset, size_t *image_size, size_t *allocation)
{
    size_t metadata, prefixes = groups && !singletons ? (size_t)(groups - 1) * 4 : 0;
    if (ckd_mul(&metadata, columns, GB_MODEL_FIELD_BYTES) ||
        ckd_add(&metadata, metadata, GB_MODEL_IMAGE_HEADER) ||
        ckd_add(&metadata, metadata, prefixes) || ckd_add(&metadata, metadata, 7))
        return -EOVERFLOW;
    *wire_offset = metadata / 8 * 8;
    if (ckd_add(image_size, *wire_offset, length) ||
        ckd_add(allocation, *image_size, sizeof(struct gb_model)) ||
        ckd_add(allocation, *allocation, image_binding_bytes(images)))
        return -EOVERFLOW;
    return 0;
}
static int admission(const void *bytes, uint32_t length, size_t limit, size_t *wire_offset,
                     size_t *image_size, size_t *allocation, struct gb_model_error *error)
{
    if (!bytes || length < GB_MODEL_HEADER)
        return fail(error, -EPROTO, 0);
    const uint8_t *source = bytes;
    if (gb_get_u32(source) != GB_MODEL_MAGIC && gb_get_u32(source) != GB_MODEL_INDEXED_MAGIC &&
        gb_get_u32(source) != GB_MODEL_DENSE_MAGIC)
        return fail(error, -EPROTO, 0);
    uint32_t columns = gb_get_u32(source + 4);
    if (columns > (length - GB_MODEL_HEADER) / GB_COLUMN_HEADER)
        return fail(error, -EPROTO, 4);
    uint32_t groups = gb_get_u32(source + 32), images = gb_get_u32(source + 36);
    if ((groups == 0) != (images == 0) || groups > images ||
        gb_model_image_catalog_bytes(groups, images) > length - GB_MODEL_HEADER)
        return fail(error, -EPROTO, 32);
    int result = sizes(columns, length, groups, images, groups == images, wire_offset, image_size,
                       allocation);
    if (result < 0)
        return fail(error, result, 4);
    if (*allocation > limit)
        return fail(error, -EMSGSIZE, 4);
    return 0;
}
static int construct(struct gb_model *model, uint8_t *destination, size_t wire_offset,
                     size_t allocation, const uint8_t *image, uint32_t length, bool copy_wire,
                     struct gb_model_error *error)
{
    bool dense = gb_get_u32(image) == GB_MODEL_DENSE_MAGIC;
    uint32_t columns = gb_get_u32(image + 4), rows = gb_get_u32(image + 8);
    uint32_t groups = gb_get_u32(image + 32), image_count = gb_get_u32(image + 36);
    *model = (struct gb_model){.references = 1,
                               .allocation = allocation,
                               .rows = rows,
                               .columns = columns,
                               .wire = image,
                               .fields = destination + GB_MODEL_IMAGE_HEADER};
    uint8_t *fields = destination + GB_MODEL_IMAGE_HEADER;
    uint8_t *retained = destination + wire_offset;
    struct value_check *checks = (void *)retained;
    uint32_t check_count = 0, text_columns = 0;
    struct gb_text_validator text = {};
    bool text_active = false, text_finished = false;
    uint32_t text_bytes = gb_get_u32(image + 28), position = GB_MODEL_HEADER, nulls = 0;
    bool ordered = true;
    int result = -EPROTO;
    for (uint32_t i = 0; i < columns; ++i) {
        if (length - position < GB_COLUMN_HEADER)
            goto invalid;
        uint32_t name_length = gb_get_u32(image + position),
                 unit_length = gb_get_u32(image + position + 4);
        uint32_t header_offset = position;
        enum gb_value_kind encoding = (enum gb_value_kind)image[position + 8];
        enum gb_value_kind kind = dense ? gb_wire_value_kind(encoding) : encoding;
        bool nullable = image[position + 9] != 0;
        if (!name_length || image[position + 9] > 1 || !gb_value_size(kind))
            goto invalid;
        position += GB_COLUMN_HEADER;
        if (name_length > length - position)
            goto invalid;
        struct gb_bytes name = {image + position, name_length};
        if (!utf8(name.data, name.length, true)) {
            result = -EILSEQ;
            goto invalid;
        }
        position += name_length;
        if (unit_length > length - position)
            goto invalid;
        if (!utf8(image + position, unit_length, true)) {
            result = -EILSEQ;
            goto invalid;
        }
        position += unit_length;
        uint32_t type = (uint32_t)kind << TYPE_SHIFT | (nullable ? ++nulls : 0);
        uint8_t *field = fields + (size_t)i * GB_MODEL_FIELD_BYTES;
        gb_put_u32(field, model->stride);
        gb_put_u32(field + 4, type);
        gb_put_u32(field + 8, header_offset);
        gb_put_u32(field + 12, name_length);
        gb_put_u32(field + 16, unit_length);
        /* All u64 bit patterns are valid. Emit only required checks, in source
         * order, into eight-byte transient records rather than walking full
         * persistent column metadata for every row. */
        if (nullable || kind != GB_VALUE_U64) {
            uint32_t check = (type & NULL_MASK) | (uint32_t)encoding << TYPE_SHIFT;
            if ((unsigned)encoding > GB_WIRE_FIXED_BASE) {
                /* Inline UTF-8 uses private check tag zero. Common nonnull
                 * columns carry the width directly. Nullable ones refer to
                 * the field that already holds their validity and wire type. */
                static_assert((UINT32_MAX - GB_MODEL_HEADER) / GB_COLUMN_HEADER +
                                  GB_WIRE_FIXED_MAX + 1 <
                              NULL_MASK);
                check = nullable ? GB_WIRE_FIXED_MAX + 1u + i : gb_wire_value_size(encoding);
            }
            checks[check_count++] = (struct value_check){model->stride, check};
        }
        text_columns += encoding == GB_VALUE_TEXT;
        if (ckd_add(&model->stride, model->stride, gb_wire_value_size(encoding))) {
            result = -EOVERFLOW;
            goto invalid;
        }
        if (i && column_compare(field - GB_MODEL_FIELD_BYTES, field, (void *)image) >= 0)
            ordered = false;
    }
    model->validity_stride = nulls / 8 + !!(nulls % 8);
    bool grouped = gb_model_grouped_images(groups, image_count);
    size_t rank_bytes = gb_get_u32(image) == GB_MODEL_INDEXED_MAGIC ? (size_t)rows * 4 : 0;
    size_t id_bytes, validity_bytes, value_bytes,
        catalog_bytes = (size_t)gb_model_image_catalog_bytes(groups, image_count), end = position;
    if (ckd_mul(&id_bytes, rows, dense ? 0u : 8u) ||
        ckd_mul(&validity_bytes, rows, model->validity_stride) ||
        ckd_mul(&value_bytes, rows, model->stride) || ckd_add(&end, end, catalog_bytes) ||
        ckd_add(&end, end, id_bytes) || ckd_add(&end, end, validity_bytes) ||
        ckd_add(&end, end, value_bytes) || ckd_add(&end, end, text_bytes) ||
        ckd_add(&end, end, rank_bytes) || end != length)
        goto invalid;
    const uint8_t *catalog = image + position;
    model->ids = catalog + catalog_bytes;
    model->validity = model->ids + id_bytes;
    model->values = model->validity + validity_bytes;
    model->text = model->values + value_bytes;
    model->rank = rank_bytes ? model->text + text_bytes : nullptr;
    /* Groups supply the binding schedule. Sparse catalogs omit count/flag
     * records; establish their boundaries directly while reading capabilities.
     * Singleton groups need no retained boundary plane. */
    uint32_t *scratch = (void *)(checks + check_count);
    uint8_t *prefixes = fields + (size_t)columns * GB_MODEL_FIELD_BYTES;
    uint32_t used = 0, seen = 0, bad = UINT32_MAX;
    if (grouped) {
        bad = gb_image_keys_unique(
            (struct gb_image_keys){.data = catalog, .stride = GB_MODEL_IMAGE_GROUP}, groups, false,
            scratch, GB_IMAGE_KEY_ADAPTIVE);
        if (bad != UINT32_MAX) {
            position = (uint32_t)(catalog - image) + bad * GB_MODEL_IMAGE_GROUP;
            goto invalid;
        }
        for (uint32_t group = 0; group < groups; ++group) {
            const uint8_t *entry = catalog + (size_t)group * GB_MODEL_IMAGE_GROUP;
            uint32_t count = gb_get_u32(entry + 8), flags = gb_get_u32(entry + 12);
            position = (uint32_t)(entry - image) + 8;
            if (!count || count > image_count - used)
                goto invalid;
            position += 4;
            if (flags & ~(uint32_t)GB_MODEL_IMAGE_SORTED)
                goto invalid;
            if (group)
                gb_put_u32(prefixes + (size_t)(group - 1) * 4, used);
            const uint8_t *handles =
                catalog + (size_t)groups * GB_MODEL_IMAGE_GROUP + (size_t)used * 8;
            bad =
                gb_image_keys_unique((struct gb_image_keys){.data = handles, .stride = 8}, count,
                                     flags & GB_MODEL_IMAGE_SORTED, scratch, GB_IMAGE_KEY_ADAPTIVE);
            if (bad != UINT32_MAX) {
                position = (uint32_t)(handles - image) + bad * 8;
                goto invalid;
            }
            used += count;
        }
        if (used != image_count) {
            position = 36;
            goto invalid;
        }
    } else if (groups) {
        while (used < image_count) {
            if (seen == groups) {
                position = 32;
                goto invalid;
            }
            if (seen && groups != image_count)
                gb_put_u32(prefixes + (size_t)(seen - 1) * 4, used);
            uint64_t capability = gb_get_u64(catalog + (size_t)used * 16);
            uint32_t after = used + 1;
            while (after < image_count && gb_get_u64(catalog + (size_t)after * 16) == capability)
                ++after;
            if (groups == image_count && after != used + 1) {
                position = (uint32_t)(catalog - image) + after * 16 - 16;
                goto invalid;
            }
            const uint8_t *handles = catalog + (size_t)used * 16 + 8;
            bad = gb_image_keys_unique((struct gb_image_keys){.data = handles, .stride = 16},
                                       after - used, false, scratch, GB_IMAGE_KEY_ADAPTIVE);
            if (bad != UINT32_MAX) {
                position = (uint32_t)(handles - image) + bad * 16;
                goto invalid;
            }
            used = after;
            ++seen;
        }
        if (seen != groups) {
            position = 32;
            goto invalid;
        }
        bad = gb_image_keys_unique(
            (struct gb_image_keys){.data = catalog,
                                   .stride = 16,
                                   .starts = groups == image_count ? nullptr : prefixes},
            groups, false, scratch, GB_IMAGE_KEY_ADAPTIVE);
        if (bad != UINT32_MAX) {
            position = (uint32_t)(catalog - image) + group_first(model, bad) * 16;
            goto invalid;
        }
    }
    /* Each wire column has >=11 schema bytes, so its eight-byte transient check
     * leaves the header and all value/text bytes available for aligned scratch.
     * Index scratch is 12*ceil(text_bytes/64) <= text_bytes+32; union scratch is
     * eight bytes per nonempty text cell, bounded by its wire values. Both fit
     * alongside the check plan in the already-admitted future owned image. */
    static_assert(GB_MODEL_HEADER >= 32 && sizeof(struct value_check) % alignof(uint64_t) == 0);
    /* The validated value extent contains eight bytes per potential text cell. */
    uint32_t potential_text = (uint32_t)((uint64_t)text_columns * rows);
    text = gb_text_begin(image, model->text, text_bytes, potential_text, checks + check_count);
    text_active = true;
    uint64_t previous_id = 0;
    for (uint32_t row = 0; row < rows && (!dense || check_count); ++row) {
        if (!dense) {
            uint32_t ordinal = row;
            if (model->rank) {
                position = (uint32_t)(model->rank - image) + row * 4;
                ordinal = gb_get_u32(image + position);
                if (ordinal >= rows)
                    goto invalid;
            }
            position = (uint32_t)(model->ids - image) + ordinal * 8;
            uint64_t id = gb_get_u64(image + position);
            if (row && id <= previous_id)
                goto invalid;
            previous_id = id;
        }
        if (nulls % 8 &&
            (model->validity[(size_t)(row + 1) * model->validity_stride - 1] >> (nulls % 8)))
            goto invalid;
        for (uint32_t col = 0; col < check_count; ++col) {
            const struct value_check *field = &checks[col];
            enum gb_value_kind kind = (enum gb_value_kind)(field->type >> TYPE_SHIFT);
            const uint8_t *p = model->values + (size_t)row * model->stride + field->offset;
            position = (uint32_t)(p - image);
            uint32_t validity = field->type, width = gb_wire_value_size(kind);
            if (!kind) {
                if (field->type <= GB_WIRE_FIXED_MAX) {
                    width = field->type;
                    validity = 0;
                } else {
                    const uint8_t *descriptor =
                        field_at(model, field->type - GB_WIRE_FIXED_MAX - 1);
                    width = (uint32_t)image[gb_get_u32(descriptor + 8) + 8] - GB_WIRE_FIXED_BASE;
                    validity = gb_get_u32(descriptor + 4);
                }
            }
            if (!present(model, row, validity)) {
                for (uint32_t j = 0; j < width; ++j)
                    if (p[j])
                        goto invalid;
            } else if (!kind) {
                if (!gb_utf8_valid(p, width)) {
                    result = -EILSEQ;
                    goto invalid;
                }
            } else if (kind == GB_VALUE_BOOL) {
                if (*p > 1)
                    goto invalid;
            } else if (kind == GB_VALUE_F64) {
                uint64_t bits = gb_get_u64(p);
                double value;
                memcpy(&value, &bits, sizeof(value));
                if (!isfinite(value))
                    goto invalid;
            } else if (kind == GB_VALUE_TEXT) {
                uint32_t offset = gb_get_u32(p), size = gb_get_u32(p + 4);
                if (offset > text_bytes || size > text_bytes - offset)
                    goto invalid;
                int checked = gb_text_accept(&text, offset, size, position);
                if (checked < 0) {
                    result = checked;
                    goto invalid;
                }
            } else if (kind == GB_VALUE_IMAGE && gb_get_u32(p) >= image_count) {
                goto invalid;
            }
        }
    }
    int checked = gb_text_finish(&text, &position);
    text_finished = true;
    if (checked < 0) {
        result = checked;
        goto invalid;
    }
    if (!ordered)
        qsort_r(fields, columns, GB_MODEL_FIELD_BYTES, column_compare, (void *)image);
    for (uint32_t i = 1; i < columns; ++i) {
        if (!column_compare(field_at(model, i - 1), field_at(model, i), (void *)image)) {
            position = gb_get_u32(field_at(model, i) + 8);
            goto invalid;
        }
    }
    memset(destination, 0, GB_MODEL_IMAGE_HEADER);
    gb_put_u32(destination, GB_MODEL_IMAGE_MAGIC);
    gb_put_u32(destination + 4, GB_MODEL_IMAGE_VERSION);
    gb_put_u32(destination + 8, length);
    gb_put_u32(destination + 12, columns);
    gb_put_u32(destination + 16, (uint32_t)(model->ids - image));
    gb_put_u32(destination + 20, model->stride);
    gb_put_u32(destination + 24, nulls);
    gb_put_u32(destination + 28, groups | (groups && groups == image_count ? IMAGE_SINGLETONS : 0));
    size_t metadata_end = GB_MODEL_IMAGE_HEADER + (size_t)columns * GB_MODEL_FIELD_BYTES +
                          (groups && groups != image_count ? (size_t)(groups - 1) * 4 : 0);
    memset(destination + metadata_end, 0, wire_offset - metadata_end);
    if (copy_wire) {
        memcpy(retained, image, length);
        model->ids = retained + (model->ids - image);
        model->validity = retained + (model->validity - image);
        model->values = retained + (model->values - image);
        model->text = retained + (model->text - image);
        model->wire = retained;
        if (model->rank)
            model->rank = retained + (model->rank - image);
    }
    *error = (struct gb_model_error){};
    return 0;
invalid:
    if (text_active && !text_finished) {
        uint32_t earlier;
        int pending = gb_text_finish(&text, &earlier);
        if (pending < 0) {
            result = pending;
            position = earlier;
        }
    }
    return fail(error, result, position);
}
int gb_model_prepare_bounded(struct gb_model **out, const void *bytes, uint32_t length,
                             size_t allocation_limit, struct gb_model_error *error)
{
    if (!out || !error)
        return -EINVAL;
    *out = nullptr;
    size_t wire_offset, image_size, allocation;
    int result =
        admission(bytes, length, allocation_limit, &wire_offset, &image_size, &allocation, error);
    if (result < 0)
        return result;
    struct gb_model *model = malloc(allocation);
    if (!model)
        return fail(error, -ENOMEM, 0);
    uint32_t images = gb_get_u32((const uint8_t *)bytes + 36);
    size_t bindings = image_binding_bytes(images);
    if (images)
        *image_bindings(model) = (struct model_image_bindings){};
    result = construct(model, (uint8_t *)(model + 1) + bindings, wire_offset, allocation, bytes,
                       length, true, error);
    if (result < 0) {
        free_sized(model, allocation);
        return result;
    }
    *out = model;
    return 0;
}
int gb_model_prepare(struct gb_model **out, const void *bytes, uint32_t length,
                     struct gb_model_error *error)
{
    return gb_model_prepare_bounded(out, bytes, length, SIZE_MAX, error);
}

int gb_model_prepare_file(int *out, const void *bytes, uint32_t length, size_t allocation_limit,
                          struct gb_model_error *error)
{
    if (!out || !error)
        return -EINVAL;
    *out = -1;
    size_t wire_offset, image_size, allocation;
    int result =
        admission(bytes, length, allocation_limit, &wire_offset, &image_size, &allocation, error);
    if (result < 0)
        return result;
    if (image_size > INT64_MAX)
        return fail(error, -EOVERFLOW, 0);
    /* The future wire region supplies validation scratch, but need not receive
     * another full source copy. Gather the completed metadata and immutable
     * validated input directly into the new file. Bulk writes outperformed both
     * demand-faulted and populated writable mappings in the matched experiment. */
    uint8_t *prepared = malloc(image_size);
    if (!prepared)
        return fail(error, -ENOMEM, 0);
    struct gb_model view;
    result = construct(&view, prepared, wire_offset, allocation, bytes, length, false, error);
    if (result < 0) {
        free_sized(prepared, image_size);
        return result;
    }
    int fd = memfd_create("gaybar-model", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0) {
        result = -errno;
        goto failed;
    }
    size_t position = 0;
    while (position < image_size) {
        struct iovec vectors[2];
        int count;
        if (position < wire_offset) {
            vectors[0] = (struct iovec){prepared + position, wire_offset - position};
            vectors[1] = (struct iovec){(void *)bytes, length};
            count = 2;
        } else {
            size_t used = position - wire_offset;
            vectors[0] = (struct iovec){(uint8_t *)bytes + used, length - used};
            count = 1;
        }
        ssize_t written = pwritev(fd, vectors, count, (off_t)position);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0) {
            result = written < 0 ? -errno : -EIO;
            goto failed;
        }
        position += (size_t)written;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        result = -errno;
        goto failed;
    }
    free_sized(prepared, image_size);
    *out = fd;
    return 0;
failed:
    if (fd >= 0)
        (void)close(fd);
    free_sized(prepared, image_size);
    return fail(error, result, 0);
}

static int image_view(struct gb_model *model, const uint8_t *image, size_t size)
{
    if (size < GB_MODEL_IMAGE_HEADER || gb_get_u32(image) != GB_MODEL_IMAGE_MAGIC ||
        gb_get_u32(image + 4) != GB_MODEL_IMAGE_VERSION)
        return -EPROTO;
    uint32_t length = gb_get_u32(image + 8), columns = gb_get_u32(image + 12),
             schema_end = gb_get_u32(image + 16), stride = gb_get_u32(image + 20),
             nulls = gb_get_u32(image + 24), groups = gb_get_u32(image + 28) & ~IMAGE_SINGLETONS;
    bool singletons = (gb_get_u32(image + 28) & IMAGE_SINGLETONS) != 0;
    if (length < GB_MODEL_HEADER || columns > (length - GB_MODEL_HEADER) / GB_COLUMN_HEADER ||
        schema_end < GB_MODEL_HEADER || schema_end > length || nulls > columns ||
        stride < columns || stride > (uint64_t)columns * GB_WIRE_FIXED_MAX)
        return -EPROTO;
    size_t wire_offset, expected, allocation;
    int result =
        sizes(columns, length, groups, 0, singletons, &wire_offset, &expected, &allocation);
    if (result < 0 || expected != size)
        return -EPROTO;
    size_t metadata_end = GB_MODEL_IMAGE_HEADER + (size_t)columns * GB_MODEL_FIELD_BYTES +
                          (groups && !singletons ? (size_t)(groups - 1) * 4 : 0);
    for (size_t i = metadata_end; i < wire_offset; ++i)
        if (image[i])
            return -EPROTO;
    const uint8_t *wire = image + wire_offset;
    bool indexed = gb_get_u32(wire) == GB_MODEL_INDEXED_MAGIC;
    bool dense = gb_get_u32(wire) == GB_MODEL_DENSE_MAGIC;
    if (!dense && stride > (uint64_t)columns * 8)
        return -EPROTO;
    if ((!indexed && !dense && gb_get_u32(wire) != GB_MODEL_MAGIC) ||
        gb_get_u32(wire + 4) != columns || gb_get_u32(wire + 32) != groups)
        return -EPROTO;
    uint32_t images = gb_get_u32(wire + 36);
    if ((groups == 0) != (images == 0) || groups > images ||
        singletons != (groups && groups == images) ||
        gb_model_image_catalog_bytes(groups, images) > schema_end - GB_MODEL_HEADER ||
        ckd_add(&allocation, allocation, image_binding_bytes(images)))
        return -EPROTO;
    uint32_t rows = gb_get_u32(wire + 8), text_bytes = gb_get_u32(wire + 28);
    uint32_t validity_stride = nulls / 8 + !!(nulls % 8);
    size_t ids, validity, values, end = schema_end;
    if (ckd_mul(&ids, rows, dense ? 0u : 8u) || ckd_mul(&validity, rows, validity_stride) ||
        ckd_mul(&values, rows, stride) || ckd_add(&end, end, ids) || ckd_add(&end, end, validity) ||
        ckd_add(&end, end, values) || ckd_add(&end, end, text_bytes) ||
        ckd_add(&end, end, indexed ? (size_t)rows * 4 : 0) || end != length)
        return -EPROTO;
    *model = (struct gb_model){.references = 1,
                               .allocation = allocation,
                               .mapping_bytes = size,
                               .rows = rows,
                               .columns = columns,
                               .stride = stride,
                               .validity_stride = validity_stride,
                               .wire = wire,
                               .fields = image + GB_MODEL_IMAGE_HEADER,
                               .rank = indexed && rows ? wire + length - (size_t)rows * 4 : nullptr,
                               .ids = wire + schema_end,
                               .validity = wire + schema_end + ids,
                               .values = wire + schema_end + ids + validity,
                               .text = wire + schema_end + ids + validity + values};
    return 0;
}
int gb_model_map_trusted(struct gb_model **out, int fd, size_t allocation_limit,
                         struct gb_model_error *error)
{
    if (!out || !error)
        return -EINVAL;
    *out = nullptr;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return fail(error, -errno, 0);
    constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return fail(error, -EPERM, 0);
    struct stat info;
    if (fstat(fd, &info) < 0)
        return fail(error, -errno, 0);
    if (!S_ISREG(info.st_mode) || info.st_size < GB_MODEL_IMAGE_HEADER ||
        (uint64_t)info.st_size > SIZE_MAX - sizeof(struct gb_model))
        return fail(error, -EPROTO, 0);
    size_t size = (size_t)info.st_size;
    if (size + sizeof(struct gb_model) > allocation_limit)
        return fail(error, -EMSGSIZE, 0);
    void *mapping = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapping == MAP_FAILED)
        return fail(error, -errno, 0);
    struct gb_model view;
    int result = image_view(&view, mapping, size);
    if (result < 0)
        goto failed;
    if (view.allocation > allocation_limit) {
        result = -EMSGSIZE;
        goto failed;
    }
    size_t owner_bytes = sizeof(struct gb_model) + image_binding_bytes(gb_get_u32(view.wire + 36));
    struct gb_model *model = malloc(owner_bytes);
    if (!model) {
        result = -ENOMEM;
        goto failed;
    }
    *model = view;
    if (gb_get_u32(model->wire + 36))
        *image_bindings(model) = (struct model_image_bindings){};
    *out = model;
    *error = (struct gb_model_error){};
    return 0;
failed:
    if (munmap(mapping, size) < 0)
        abort();
    return fail(error, result, 0);
}

void gb_model_acquire(struct gb_model *model)
{
    if (!model || model->references == UINT64_MAX)
        abort();
    ++model->references;
}
void gb_model_release(struct gb_model *model)
{
    if (model && !--model->references) {
        uint32_t images = gb_model_image_count(model);
        size_t owner_bytes = sizeof(*model) + image_binding_bytes(images);
        if (images) {
            struct model_image_bindings *bound = image_bindings(model);
            for (uint32_t i = 0; i < bound->bound; ++i)
                bound->release(bound->assets[i]);
        }
        if (model->mapping_bytes) {
            /* This is an entire mapping at file offset zero, never a middle
             * VMA split. A failure means the native ownership/syscall contract
             * was violated; do not silently discard an unreclaimed mapping. */
            if (munmap((void *)(model->fields - GB_MODEL_IMAGE_HEADER), model->mapping_bytes) < 0)
                abort();
            free_sized(model, owner_bytes);
        } else
            free_sized(model, model->allocation);
    }
}
uint32_t gb_model_image_count(const struct gb_model *model)
{
    return model ? gb_get_u32(model->wire + 36) : 0;
}
uint32_t gb_model_image_groups(const struct gb_model *model)
{
    return model ? gb_get_u32(model->wire + 32) : 0;
}
int gb_model_image_group_at(const struct gb_model *model, uint32_t group,
                            struct gb_model_image_scope *out)
{
    uint32_t groups = gb_model_image_groups(model), images = gb_model_image_count(model);
    if (!model || !out || group >= groups)
        return -EINVAL;
    const uint8_t *catalog = model->ids - (size_t)gb_model_image_catalog_bytes(groups, images);
    uint32_t first = group_first(model, group),
             end = group + 1 < groups ? group_first(model, group + 1) : images;
    const uint8_t *record =
        catalog + (size_t)(gb_model_grouped_images(groups, images) ? group : first) * 16;
    bool grouped = gb_model_grouped_images(groups, images);
    const uint8_t *resources =
        model->ids - (size_t)(images - first) * (grouped ? 8u : 16u) + (grouped ? 0 : 8);
    *out = (struct gb_model_image_scope){gb_get_u64(record),
                                         first,
                                         end - first,
                                         (uint32_t)(record - model->wire),
                                         resources,
                                         grouped ? 8u : 16u,
                                         (uint32_t)(resources - model->wire)};
    return 0;
}
int gb_model_image_resource(const struct gb_model *model, uint32_t index, uint64_t *out)
{
    uint32_t count = gb_model_image_count(model);
    if (!model || !out || index >= count)
        return -EINVAL;
    bool grouped = gb_model_grouped_images(gb_model_image_groups(model), count);
    *out =
        gb_get_u64(model->ids - (size_t)(count - index) * (grouped ? 8u : 16u) + (grouped ? 0 : 8));
    return 0;
}
int gb_model_image_key(const struct gb_model *model, uint32_t index, uint64_t *capability,
                       uint64_t *resource)
{
    if (!model || !capability || !resource || index >= gb_model_image_count(model))
        return -EINVAL;
    if (!gb_model_grouped_images(gb_model_image_groups(model), gb_model_image_count(model))) {
        const uint8_t *key = model->ids - (size_t)(gb_model_image_count(model) - index) * 16;
        *capability = gb_get_u64(key);
        *resource = gb_get_u64(key + 8);
        return 0;
    }
    uint32_t low = 0, high = gb_model_image_groups(model);
    while (low + 1 < high) {
        uint32_t mid = low + (high - low) / 2;
        if (group_first(model, mid) <= index)
            low = mid;
        else
            high = mid;
    }
    struct gb_model_image_scope scope;
    int r = gb_model_image_group_at(model, low, &scope);
    if (r)
        return r;
    r = gb_model_image_resource(model, index, resource);
    if (!r)
        *capability = scope.capability;
    return r;
}
int gb_model_image_origin(const struct gb_model *model, uint32_t index, uint32_t *offset)
{
    uint32_t count = gb_model_image_count(model);
    if (!model || !offset || index >= count)
        return -EINVAL;
    bool grouped = gb_model_grouped_images(gb_model_image_groups(model), count);
    *offset = (uint32_t)(model->ids - model->wire) - (count - index) * (grouped ? 8u : 16u) +
              (grouped ? 0 : 8);
    return 0;
}
int gb_model_bind_image(struct gb_model *model, uint32_t index, struct gb_pixel_asset *asset,
                        void (*release)(struct gb_pixel_asset *))
{
    if (!model || !asset || !release || index >= gb_model_image_count(model))
        return -EINVAL;
    if (model->references != 1)
        return -EBUSY;
    struct model_image_bindings *bindings = image_bindings(model);
    if (index != bindings->bound)
        return -ESTALE;
    if (bindings->bound && bindings->release != release)
        return -EXDEV;
    bindings->release = release;
    bindings->assets[index] = asset;
    ++bindings->bound;
    return 0;
}
int gb_model_image(const struct gb_model *model, uint32_t index, struct gb_pixel_asset **out)
{
    uint32_t count = gb_model_image_count(model);
    if (!model || !out || index >= count)
        return -EINVAL;
    const struct model_image_bindings *bindings = image_bindings(model);
    if (bindings->bound != count)
        return -EAGAIN;
    *out = bindings->assets[index];
    return 0;
}
uint32_t gb_model_rows(const struct gb_model *model)
{
    return model->rows;
}
uint32_t gb_model_columns(const struct gb_model *model)
{
    return model->columns;
}
uint64_t gb_model_observed(const struct gb_model *model)
{
    return gb_get_u64(model->wire + 12);
}
uint64_t gb_model_source(const struct gb_model *model)
{
    return gb_get_u64(model->wire + 20);
}
bool gb_model_rows_indexed(const struct gb_model *model)
{
    return model && model->rank;
}
static uint32_t row_at_rank(const struct gb_model *model, uint32_t rank)
{
    return model->rank ? gb_get_u32(model->rank + (size_t)rank * 4) : rank;
}
uint64_t gb_model_row_id(const struct gb_model *model, uint32_t row)
{
    return model->validity == model->ids ? row : gb_get_u64(model->ids + (size_t)row * 8);
}
int gb_model_find_row(const struct gb_model *model, uint64_t id, uint32_t *row)
{
    if (!model || !row)
        return -EINVAL;
    if (model->validity == model->ids) {
        if (id >= model->rows)
            return -ENOENT;
        *row = (uint32_t)id;
        return 0;
    }
    uint32_t low = 0, high = model->rows;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        uint64_t value = gb_model_row_id(model, row_at_rank(model, middle));
        if (value < id)
            low = middle + 1;
        else
            high = middle;
    }
    if (low == model->rows || gb_model_row_id(model, row_at_rank(model, low)) != id)
        return -ENOENT;
    *row = row_at_rank(model, low);
    return 0;
}
int gb_model_find_column(const struct gb_model *model, struct gb_bytes name, uint32_t *column)
{
    if (!model || !column || (name.length && !name.data))
        return -EINVAL;
    uint32_t low = 0, high = model->columns;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (bytes_compare(column_name(model->wire, field_at(model, middle)), name) < 0)
            low = middle + 1;
        else
            high = middle;
    }
    if (low == model->columns ||
        bytes_compare(column_name(model->wire, field_at(model, low)), name))
        return -ENOENT;
    *column = low;
    return 0;
}
int gb_model_column(const struct gb_model *model, uint32_t index, struct gb_column_spec *spec)
{
    if (!model || !spec || index >= model->columns)
        return -EINVAL;
    *spec = column_spec(model, index);
    return 0;
}
int gb_model_get(const struct gb_model *model, uint32_t row, uint32_t column,
                 struct gb_model_value *value)
{
    if (!model || !value || row >= model->rows || column >= model->columns)
        return -EINVAL;
    const uint8_t *field = field_at(model, column);
    uint32_t type = gb_get_u32(field + 4);
    *value = (struct gb_model_value){.kind = (enum gb_value_kind)(type >> TYPE_SHIFT),
                                     .present = present(model, row, type)};
    if (!value->present)
        return 0;
    const uint8_t *p = model->values + (size_t)row * model->stride + gb_get_u32(field);
    switch (value->kind) {
    case GB_VALUE_U64:
        if (model->validity == model->ids) {
            uint8_t encoding = model->wire[gb_get_u32(field + 8) + 8];
            if (encoding == GB_WIRE_U16) {
                value->integer = (uint32_t)p[0] | (uint32_t)p[1] << 8;
                break;
            }
            if (encoding == GB_WIRE_U32) {
                value->integer = gb_get_u32(p);
                break;
            }
        }
        value->integer = gb_get_u64(p);
        break;
    case GB_VALUE_BOOL:
        value->boolean = *p;
        break;
    case GB_VALUE_F64: {
        uint64_t bits = gb_get_u64(p);
        memcpy(&value->real, &bits, 8);
        break;
    }
    case GB_VALUE_TEXT: {
        uint32_t encoding =
            model->validity == model->ids ? model->wire[gb_get_u32(field + 8) + 8] : 0;
        if (encoding > GB_WIRE_FIXED_BASE)
            value->text = (struct gb_bytes){p, encoding - GB_WIRE_FIXED_BASE};
        else
            value->text = (struct gb_bytes){model->text + gb_get_u32(p), gb_get_u32(p + 4)};
        break;
    }
    case GB_VALUE_IMAGE:
        value->image = gb_get_u32(p);
        break;
    }
    return 0;
}
bool gb_model_same_schema(const struct gb_model *a, const struct gb_model *b)
{
    if (!a || !b || a->columns != b->columns)
        return false;
    for (uint32_t i = 0; i < a->columns; ++i) {
        struct gb_column_spec x = column_spec(a, i), y = column_spec(b, i);
        if (x.kind != y.kind || x.nullable != y.nullable || bytes_compare(x.name, y.name) ||
            bytes_compare(x.unit, y.unit))
            return false;
    }
    return true;
}

void gb_model_changes_begin(struct gb_model_row_changes *changes, struct gb_model *before,
                            struct gb_model *after)
{
    *changes = (struct gb_model_row_changes){
        .before = before,
        .after = after,
        .reset = before && after && gb_model_source(before) != gb_model_source(after)};
    if (before)
        gb_model_acquire(before);
    if (after)
        gb_model_acquire(after);
    if (before == after && before)
        changes->old_row = changes->new_row = before->rows;
}
bool gb_model_changes_next(struct gb_model_row_changes *changes, struct gb_model_row_change *change)
{
    uint32_t old_count = changes->before ? changes->before->rows : 0;
    uint32_t new_count = changes->after ? changes->after->rows : 0;
    while (changes->old_row < old_count || changes->new_row < new_count) {
        bool old = changes->old_row < old_count, next = changes->new_row < new_count;
        uint32_t a = old ? row_at_rank(changes->before, changes->old_row) : 0;
        uint32_t b = next ? row_at_rank(changes->after, changes->new_row) : 0;
        uint64_t old_id = old ? gb_model_row_id(changes->before, a) : 0;
        uint64_t new_id = next ? gb_model_row_id(changes->after, b) : 0;
        if (old && (!next || changes->reset || old_id < new_id)) {
            *change =
                (struct gb_model_row_change){gb_model_source(changes->before), old_id, a, false};
            ++changes->old_row;
            return true;
        }
        if (next && (!old || new_id < old_id)) {
            *change =
                (struct gb_model_row_change){gb_model_source(changes->after), new_id, b, true};
            ++changes->new_row;
            return true;
        }
        ++changes->old_row;
        ++changes->new_row;
    }
    return false;
}
void gb_model_changes_end(struct gb_model_row_changes *changes)
{
    gb_model_release(changes->before);
    gb_model_release(changes->after);
    *changes = (struct gb_model_row_changes){};
}
