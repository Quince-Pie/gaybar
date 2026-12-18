#include "provider.h"
#include "error.h"

int gb_provider_header_read(const void *bytes, uint32_t length, struct gb_provider_header *header)
{
    if (!bytes || !header || length < GB_PROVIDER_HEADER)
        return -GB_EPROTO;
    const uint8_t *p = bytes;
    uint16_t call = (uint16_t)((uint16_t)p[4] | (uint16_t)p[5] << 8);
    uint16_t base = (uint16_t)(call & (uint16_t)~GB_PROVIDER_REPLY);
    if (gb_get_u32(p) != GB_PROVIDER_MAGIC || p[6] || p[7] || base < GB_PROVIDER_INIT ||
        base > GB_PROVIDER_QUIESCE || gb_get_u32(p + 8) != length)
        return -GB_EPROTO;
    uint32_t count = gb_get_u32(p + 12);
    if (count > (length - GB_PROVIDER_HEADER) / GB_RECORD_HEADER)
        return -GB_EPROTO;
    *header = (struct gb_provider_header){.call = (enum gb_provider_call)call,
                                          .length = length,
                                          .records = count,
                                          .epoch = gb_get_u64(p + 16),
                                          .sequence = gb_get_u64(p + 24)};
    if (!header->epoch || !header->sequence)
        return -GB_EPROTO;
    return 0;
}

void gb_provider_header_write(uint8_t *bytes, const struct gb_provider_header *header)
{
    gb_put_u32(bytes, GB_PROVIDER_MAGIC);
    bytes[4] = (uint8_t)header->call;
    bytes[5] = (uint8_t)(header->call >> 8);
    bytes[6] = bytes[7] = 0;
    gb_put_u32(bytes + 8, header->length);
    gb_put_u32(bytes + 12, header->records);
    gb_put_u64(bytes + 16, header->epoch);
    gb_put_u64(bytes + 24, header->sequence);
}

int gb_provider_record_read(const void *bytes, uint32_t length, uint32_t position,
                            struct gb_record_view *record)
{
    if (!bytes || !record || position < GB_PROVIDER_HEADER || position > length ||
        length - position < GB_RECORD_HEADER)
        return -GB_EPROTO;
    const uint8_t *p = bytes;
    uint32_t size = gb_get_u32(p + position);
    if (size < GB_RECORD_HEADER || size > length - position || p[position + 6] || p[position + 7])
        return -GB_EPROTO;
    uint16_t kind = (uint16_t)((uint16_t)p[position + 4] | (uint16_t)p[position + 5] << 8);
    *record = (struct gb_record_view){
        .kind = (enum gb_record_kind)kind,
        .operation = gb_get_u64(p + position + 8),
        .payload = {p + position + GB_RECORD_HEADER, size - GB_RECORD_HEADER},
        .source_offset = position};
    return 0;
}

int gb_provider_records_read(const void *bytes, uint32_t length, struct gb_record_view *records,
                             uint32_t capacity, struct gb_provider_header *header)
{
    int result = gb_provider_header_read(bytes, length, header);
    if (result < 0)
        return result;
    if (header->records > capacity || (header->records && !records))
        return -GB_ENOSPC;
    uint32_t position = GB_PROVIDER_HEADER;
    for (uint32_t i = 0; i < header->records; ++i) {
        result = gb_provider_record_read(bytes, length, position, &records[i]);
        if (result < 0)
            return result;
        position += GB_RECORD_HEADER + records[i].payload.length;
    }
    return position == length ? 0 : -GB_EPROTO;
}
