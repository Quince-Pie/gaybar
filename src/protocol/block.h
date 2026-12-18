#ifndef GAYBAR_PROTOCOL_BLOCK_H
#define GAYBAR_PROTOCOL_BLOCK_H
#include "value.h"

enum gb_block_command : uint32_t {
    GB_BLOCK_READ = 1,
    GB_BLOCK_WRITE,
    GB_BLOCK_FLUSH,
    GB_BLOCK_DISCARD,
    GB_BLOCK_INFO
};
enum : uint32_t { GB_BLOCK_FUA = 1, GB_BLOCK_HEADER = 32, GB_BLOCK_INFO_BYTES = 16 };
struct gb_block_request {
    uint64_t capability, offset, length;
    enum gb_block_command command;
    uint32_t flags;
    struct gb_bytes bytes;
};
struct gb_block_info {
    uint64_t capacity;
    uint32_t chunk_bytes;
    bool writable;
};
/* Little-endian capability, offset, length, command, flags. Only WRITE
 * carries a body. A DISCARD extent uses the full u64 length independently of
 * the staging budget. READ and WRITE fragments may begin between sectors. */
int gb_block_request_size(const struct gb_block_request *request, uint32_t *bytes);
int gb_block_request_read(struct gb_block_request *out, struct gb_bytes payload);
void gb_block_request_header(uint8_t out[GB_BLOCK_HEADER], const struct gb_block_request *request);
int gb_block_info_read(struct gb_block_info *out, struct gb_bytes payload);
void gb_block_info_write(uint8_t out[GB_BLOCK_INFO_BYTES], const struct gb_block_info *info);
#endif
