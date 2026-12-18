#ifndef GAYBAR_PROTOCOL_IMAGE_H
#define GAYBAR_PROTOCOL_IMAGE_H
#include "value.h"
enum gb_image_command : uint32_t {
    GB_IMAGE_BEGIN = 1,
    GB_IMAGE_APPEND,
    GB_IMAGE_FINISH,
    GB_IMAGE_DROP,
    GB_IMAGE_BEGIN_ENCODED
};
static inline bool gb_image_is_begin(enum gb_image_command command)
{
    return command == GB_IMAGE_BEGIN || command == GB_IMAGE_BEGIN_ENCODED;
}
enum : uint32_t { GB_IMAGE_REQUEST_HEADER = 40, GB_IMAGE_RESULT_BYTES = 32 };
struct gb_image_request {
    uint64_t capability, source, resource, argument;
    enum gb_image_command command;
    struct gb_bytes bytes;
};
struct gb_image_result {
    enum gb_image_command command;
    uint64_t resource, error_offset;
    uint32_t representation;
    bool catalog_pressure; /* FINISH could not admit the prepared asset in the parent pool. */
};
/* Request: capability/source/resource/argument u64, command/reserved u32.
 * BEGIN carries a total GPI1 byte length in argument and resource=0.
 * BEGIN_ENCODED carries a positive compressed image length in the same field.
 * APPEND carries bytes after the header, with argument=0. FINISH/DROP carry
 * only resource. Sources qualify the exact native preparation instance.
 * Result fields are command/reserved u32, resource/error_offset u64 and
 * representation/catalog_pressure u32. Outer service framing supplies operation/status. */
int gb_image_request_read(struct gb_image_request *out, struct gb_bytes bytes);
int gb_image_request_size(const struct gb_image_request *request, uint32_t *bytes);
void gb_image_request_header(uint8_t out[GB_IMAGE_REQUEST_HEADER],
                             const struct gb_image_request *request);
int gb_image_result_read(struct gb_image_result *out, struct gb_bytes bytes);
void gb_image_result_write(uint8_t out[GB_IMAGE_RESULT_BYTES],
                           const struct gb_image_result *result);
#endif
