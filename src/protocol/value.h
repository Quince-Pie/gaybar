#ifndef GAYBAR_PROTOCOL_VALUE_H
#define GAYBAR_PROTOCOL_VALUE_H

#include <stddef.h>
#include <stdint.h>

struct gb_bytes {
    const uint8_t *data;
    uint32_t length;
};
#define GB_BYTES_INITIALIZER(text) {(const uint8_t *)(text), sizeof(text) - 1}
#define GB_BYTES_LITERAL(text) ((struct gb_bytes)GB_BYTES_INITIALIZER(text))

enum gb_value_kind : uint8_t {
    GB_VALUE_U64 = 1,
    GB_VALUE_F64,
    GB_VALUE_BOOL,
    GB_VALUE_TEXT,
    GB_VALUE_IMAGE
};
struct gb_column_spec {
    struct gb_bytes name, unit;
    enum gb_value_kind kind;
    bool nullable;
};

/* Natural-order models have strictly increasing IDs. Indexed models carry
 * distinct stable IDs in presentation order and append a u32 row ordinal per
 * increasing ID after text. Strict increase through this bounded index proves
 * both uniqueness and complete coverage without a bitmap. Schema
 * order determines packed row values; native preparation canonicalizes names.
 * Header: magic u32, columns u32, rows u32, observed_ns u64, source u64,
 * text_bytes/group_count/image_count u32. A column is name_length u32, unit_length u32, kind u8,
 * nullable u8, then name/unit UTF-8 bytes. Schema is followed by image groups
 * (capability u64, positive count u32, flags u32) and flattened resource handles
 * (u64), then row IDs,
 * nullable-cell bitmaps (one per row), packed value rows, then text storage.
 * A text value is offset/length u32 relative to that final storage. An image
 * cell is a u32 index into the flattened resource handles. Capabilities are
 * unique across groups, handles unique within their group. SORTED asserts
 * strictly increasing unsigned handles, permitting linear native validation. */
enum : uint32_t {
    GB_MODEL_MAGIC = 0x324d4247,
    GB_MODEL_DENSE_MAGIC = 0x32444247,   /* GBD2. Row ID equals ordinal, no ID plane. */
    GB_MODEL_INDEXED_MAGIC = 0x32494247, /* GBI2 */
    GB_MODEL_HEADER = 40,
    GB_COLUMN_HEADER = 10,
    GB_MODEL_IMAGE_GROUP = 16,
    GB_MODEL_IMAGE_SORTED = 1
};
struct gb_model_image_group {
    uint64_t capability;
    const uint64_t *resources;
    uint32_t count;
};
/* Dense groups save repeated capabilities; mostly singleton catalogs use flat
 * capability/resource pairs. The counts select one representation unambiguously.
 * Ties retain explicit groups, avoiding boundary discovery at no byte cost. */
static inline bool gb_model_grouped_images(uint32_t groups, uint32_t images)
{
    return groups && (uint64_t)groups * 2 <= images;
}
static inline uint64_t gb_model_image_catalog_bytes(uint32_t groups, uint32_t images)
{
    return gb_model_grouped_images(groups, images)
               ? (uint64_t)groups * GB_MODEL_IMAGE_GROUP + (uint64_t)images * 8
               : (uint64_t)images * 16;
}

static inline uint32_t gb_value_size(enum gb_value_kind kind)
{
    return kind == GB_VALUE_BOOL                           ? 1
           : kind == GB_VALUE_IMAGE                        ? 4
           : kind >= GB_VALUE_U64 && kind <= GB_VALUE_TEXT ? 8
                                                           : 0;
}

/* A dense column may store an unsigned integer or fixed-width UTF-8 inline.
 * The remaining byte tags encode lengths 1..248; the normal TEXT encoding
 * covers variable-size and longer strings. Both expose the same logical TEXT. */
#define GB_WIRE_U16 ((enum gb_value_kind)6)
#define GB_WIRE_U32 ((enum gb_value_kind)7)
enum { GB_WIRE_FIXED_BASE = 7, GB_WIRE_FIXED_MAX = UINT8_MAX - GB_WIRE_FIXED_BASE };
#define GB_WIRE_FIXED_TEXT(bytes)                                                                  \
    ((enum gb_value_kind)(                                                                         \
        (bytes) >= 1 && (bytes) <= GB_WIRE_FIXED_MAX ? GB_WIRE_FIXED_BASE + (bytes) : 0))
static inline enum gb_value_kind gb_wire_value_kind(enum gb_value_kind encoding)
{
    if (encoding == GB_WIRE_U16 || encoding == GB_WIRE_U32)
        return GB_VALUE_U64;
    return (unsigned)encoding > GB_WIRE_FIXED_BASE ? GB_VALUE_TEXT : encoding;
}
static inline uint32_t gb_wire_value_size(enum gb_value_kind encoding)
{
    return encoding == GB_WIRE_U16                   ? 2u
           : encoding == GB_WIRE_U32                 ? 4u
           : (unsigned)encoding > GB_WIRE_FIXED_BASE ? (unsigned)encoding - GB_WIRE_FIXED_BASE
                                                     : gb_value_size(encoding);
}
#endif
