#include "pixels.h"
#include "error.h"
#include "worker/wire.h"
#include <stdckdint.h>
#include <string.h>

static int fail(struct gb_pixel_error *error, int code, uint64_t offset, uint32_t index)
{
    if (error)
        *error = (struct gb_pixel_error){code, offset, index};
    return code;
}
static bool order_valid(enum gb_pixel_order order)
{
    return gb_pixel_canonical(order) || order == GB_PIXELS_ARGB8;
}
static int dimensions(uint32_t width, uint32_t height, enum gb_pixel_order order, uint64_t *bytes)
{
    uint64_t n = (uint64_t)width * height;
    if (!width || !height || ckd_mul(bytes, n, gb_pixel_size(order)))
        return -GB_ERANGE;
    return 0;
}
int gb_pixels_open(struct gb_pixel_family *out, const void *data, size_t length,
                   struct gb_pixel_error *error)
{
    if (!out || !data || length < GB_PIXELS_HEADER)
        return fail(error, -GB_EINVAL, 0, UINT32_MAX);
    const uint8_t *p = data;
    uint32_t count = gb_get_u32(p + 16);
    enum gb_pixel_order order = (enum gb_pixel_order)gb_get_u32(p + 4);
    if (gb_get_u32(p) != GB_PIXELS_MAGIC || !order_valid(order) || gb_get_u64(p + 8) != length ||
        !count || gb_get_u32(p + 20))
        return fail(error, -GB_EPROTO, 0, UINT32_MAX);
    uint64_t cursor = GB_PIXELS_HEADER + (uint64_t)count * GB_PIXELS_RECORD;
    if (cursor > length)
        return fail(error, -GB_EPROTO, 16, UINT32_MAX);
    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t at = GB_PIXELS_HEADER + (uint64_t)i * GB_PIXELS_RECORD;
        const uint8_t *r = p + (size_t)at;
        uint32_t ordinal = gb_get_u32(r + 16);
        uint64_t bytes;
        if (dimensions(gb_get_u32(r), gb_get_u32(r + 4), order, &bytes) ||
            gb_get_u64(r + 8) != cursor || bytes > length - cursor || (i && ordinal <= previous))
            return fail(error, -GB_EPROTO, at, i);
        cursor += bytes;
        previous = ordinal;
    }
    if (cursor != length)
        return fail(error, -GB_EPROTO, cursor, count);
    *out = (struct gb_pixel_family){p, length, count, order};
    if (error)
        *error = (struct gb_pixel_error){};
    return 0;
}
int gb_pixels_at(const struct gb_pixel_family *family, uint32_t index,
                 struct gb_pixel_representation *out)
{
    if (!family || !out || index >= family->count)
        return -GB_ERANGE;
    const uint8_t *r = family->data + GB_PIXELS_HEADER + (size_t)index * GB_PIXELS_RECORD;
    uint32_t w = gb_get_u32(r), h = gb_get_u32(r + 4);
    *out = (struct gb_pixel_representation){family->data + (size_t)gb_get_u64(r + 8),
                                            (uint64_t)w * h * gb_pixel_size(family->order), w, h,
                                            gb_get_u32(r + 16)};
    return 0;
}
int gb_pixels_encode_begin(struct gb_pixel_encoder *out, const struct gb_pixel_source *source)
{
    if (!out || !source || !source->at || !source->count || !order_valid(source->order))
        return -GB_EINVAL;
    uint64_t length = GB_PIXELS_HEADER + (uint64_t)source->count * GB_PIXELS_RECORD;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < source->count; ++i) {
        struct gb_pixel_representation p;
        int r = source->at(source->owner, i, &p);
        if (r)
            return r < 0 ? r : -GB_EPROTO;
        uint64_t bytes;
        if (!p.pixels || dimensions(p.width, p.height, source->order, &bytes) || bytes != p.bytes ||
            bytes > SIZE_MAX || (i && p.ordinal <= previous))
            return -GB_EINVAL;
        if (ckd_add(&length, length, bytes))
            return -GB_EOVERFLOW;
        previous = p.ordinal;
    }
    struct gb_pixel_encoder e = {.source = *source,
                                 .length = length,
                                 .pixel_offset =
                                     GB_PIXELS_HEADER + (uint64_t)source->count * GB_PIXELS_RECORD};
    gb_put_u32(e.metadata, GB_PIXELS_MAGIC);
    gb_put_u32(e.metadata + 4, source->order);
    gb_put_u64(e.metadata + 8, length);
    gb_put_u32(e.metadata + 16, source->count);
    *out = e;
    return 0;
}
int gb_pixels_encode_next(struct gb_pixel_encoder *e, uint32_t max_bytes, struct gb_bytes *out)
{
    if (!e || !out || !max_bytes)
        return -GB_EINVAL;
    if (e->offered > max_bytes)
        return -GB_EMSGSIZE;
    if (e->position == e->length)
        return 0;
    const uint8_t *data;
    uint64_t available;
    if (e->position < GB_PIXELS_HEADER) {
        data = e->metadata + (size_t)e->position;
        available = GB_PIXELS_HEADER - e->position;
    } else if (e->entry < e->source.count) {
        if (!e->loaded) {
            int r = e->source.at(e->source.owner, e->entry, &e->current);
            if (r)
                return r < 0 ? r : -GB_EPROTO;
            gb_put_u32(e->metadata, e->current.width);
            gb_put_u32(e->metadata + 4, e->current.height);
            gb_put_u64(e->metadata + 8, e->pixel_offset);
            gb_put_u32(e->metadata + 16, e->current.ordinal);
            e->loaded = true;
        }
        data = e->metadata + e->used;
        available = GB_PIXELS_RECORD - e->used;
    } else {
        if (!e->loaded) {
            int r = e->source.at(e->source.owner, e->pixel, &e->current);
            if (r)
                return r < 0 ? r : -GB_EPROTO;
            e->loaded = true;
        }
        uint64_t consumed = e->position - e->pixel_offset;
        data = e->current.pixels + (size_t)consumed;
        available = e->current.bytes - consumed;
    }
    uint32_t n = available > max_bytes ? max_bytes : (uint32_t)available;
    if (e->offered)
        n = e->offered;
    else
        e->offered = n;
    *out = (struct gb_bytes){data, n};
    return 1;
}
int gb_pixels_encode_consume(struct gb_pixel_encoder *e, uint32_t bytes)
{
    if (!e || !bytes || bytes != e->offered)
        return -GB_EINVAL;
    uint64_t old = e->position;
    e->position += bytes;
    e->offered = 0;
    if (old < GB_PIXELS_HEADER)
        return 0;
    if (e->entry < e->source.count) {
        e->used += bytes;
        if (e->used == GB_PIXELS_RECORD) {
            e->pixel_offset += e->current.bytes;
            e->used = 0;
            e->loaded = false;
            if (++e->entry == e->source.count)
                e->pixel_offset = GB_PIXELS_HEADER + (uint64_t)e->source.count * GB_PIXELS_RECORD;
        }
    } else if (e->position - e->pixel_offset == e->current.bytes) {
        e->pixel_offset = e->position;
        ++e->pixel;
        e->loaded = false;
    }
    return 0;
}
int gb_pixels_encode_detach(struct gb_pixel_encoder *e)
{
    if (!e || e->offered)
        return -GB_EINVAL;
    e->loaded = false;
    e->current = (struct gb_pixel_representation){};
    return 0;
}
