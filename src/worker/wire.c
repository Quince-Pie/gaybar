#include "wire.h"

#include <errno.h>

void gb_worker_encode(uint8_t out[GB_WORKER_HEADER_BYTES], const struct gb_worker_header *header)
{
    gb_put_u32(out, 0x34574247); /* GBW4 */
    out[4] = 4;
    out[5] = 0;
    out[6] = (uint8_t)header->type;
    out[7] = (uint8_t)(header->type >> 8);
    gb_put_u32(out + 8, header->length);
    gb_put_u32(out + 12, (uint32_t)header->status);
    gb_put_u64(out + 16, header->epoch);
    gb_put_u64(out + 24, header->sequence);
}

int gb_worker_decode(const uint8_t in[GB_WORKER_HEADER_BYTES], struct gb_worker_header *header)
{
    if (gb_get_u32(in) != 0x34574247 || in[4] != 4 || in[5] || in[7] || in[6] < GB_WORKER_INIT ||
        in[6] > GB_WORKER_DETACH)
        return -EPROTO;
    *header = (struct gb_worker_header){.type = (enum gb_worker_message)in[6],
                                        .length = gb_get_u32(in + 8),
                                        .status = (int32_t)gb_get_u32(in + 12),
                                        .epoch = gb_get_u64(in + 16),
                                        .sequence = gb_get_u64(in + 24)};
    return 0;
}

int gb_worker_records(const uint8_t *bytes, uint32_t length, uint32_t *count)
{
    if (!count || (length && !bytes))
        return -EINVAL;
    uint32_t position = 0, records = 0;
    while (position < length) {
        if (length - position < 4)
            return -EPROTO;
        uint32_t size = gb_get_u32(bytes + position);
        position += 4;
        if (size > length - position)
            return -EPROTO;
        position += size;
        ++records; /* Every record occupies at least four bytes. */
    }
    *count = records;
    return 0;
}
