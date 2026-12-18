#include "block.h"
#include "error.h"
#include "worker/wire.h"
#include <stdckdint.h>

int gb_block_request_size(const struct gb_block_request *r, uint32_t *bytes)
{
    if (!r || !bytes || !r->capability ||
        (r->flags && (r->command != GB_BLOCK_WRITE || r->flags != GB_BLOCK_FUA)))
        return -GB_EINVAL;
    switch (r->command) {
    case GB_BLOCK_WRITE:
        if (!r->bytes.data || !r->bytes.length || r->bytes.length != r->length)
            return -GB_EINVAL;
        break;
    case GB_BLOCK_READ:
    case GB_BLOCK_DISCARD:
        if (!r->length || r->bytes.length ||
            (r->command == GB_BLOCK_READ && r->length > UINT32_MAX))
            return -GB_EINVAL;
        break;
    case GB_BLOCK_FLUSH:
    case GB_BLOCK_INFO:
        if (r->offset || r->length || r->bytes.length)
            return -GB_EINVAL;
        break;
    default:
        return -GB_EINVAL;
    }
    uint32_t size;
    if (ckd_add(&size, GB_BLOCK_HEADER, r->bytes.length))
        return -GB_EOVERFLOW;
    *bytes = size;
    return 0;
}
int gb_block_request_read(struct gb_block_request *out, struct gb_bytes payload)
{
    if (!out || !payload.data || payload.length < GB_BLOCK_HEADER)
        return -GB_EPROTO;
    const uint8_t *p = payload.data;
    struct gb_block_request request = {
        gb_get_u64(p),      gb_get_u64(p + 8),
        gb_get_u64(p + 16), (enum gb_block_command)gb_get_u32(p + 24),
        gb_get_u32(p + 28), {p + GB_BLOCK_HEADER, payload.length - GB_BLOCK_HEADER}};
    uint32_t size;
    if (gb_block_request_size(&request, &size))
        return -GB_EPROTO;
    *out = request;
    return 0;
}
void gb_block_request_header(uint8_t out[GB_BLOCK_HEADER], const struct gb_block_request *r)
{
    gb_put_u64(out, r->capability);
    gb_put_u64(out + 8, r->offset);
    gb_put_u64(out + 16, r->length);
    gb_put_u32(out + 24, r->command);
    gb_put_u32(out + 28, r->flags);
}
int gb_block_info_read(struct gb_block_info *out, struct gb_bytes payload)
{
    if (!out || !payload.data || payload.length != GB_BLOCK_INFO_BYTES)
        return -GB_EPROTO;
    uint64_t capacity = gb_get_u64(payload.data);
    uint32_t chunk = gb_get_u32(payload.data + 8), writable = gb_get_u32(payload.data + 12);
    if (!capacity || capacity > INT64_MAX || capacity % 512 || !chunk || writable > 1)
        return -GB_EPROTO;
    *out = (struct gb_block_info){capacity, chunk, writable != 0};
    return 0;
}
void gb_block_info_write(uint8_t out[GB_BLOCK_INFO_BYTES], const struct gb_block_info *info)
{
    gb_put_u64(out, info->capacity);
    gb_put_u32(out + 8, info->chunk_bytes);
    gb_put_u32(out + 12, info->writable);
}
