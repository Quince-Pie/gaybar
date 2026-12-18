#include "image.h"
#include "error.h"
#include "pixels.h"
#include "worker/wire.h"
#include <stdckdint.h>

int gb_image_request_size(const struct gb_image_request *r, uint32_t *bytes)
{
    if (!r || !bytes || !r->capability || !r->source || (r->bytes.length && !r->bytes.data))
        return -GB_EINVAL;
    if (gb_image_is_begin(r->command)
            ? r->resource || r->argument < (r->command == GB_IMAGE_BEGIN ? GB_PIXELS_HEADER : 1u) ||
                  r->bytes.length
        : r->command == GB_IMAGE_APPEND ? !r->resource || r->argument || !r->bytes.length
        : r->command == GB_IMAGE_FINISH || r->command == GB_IMAGE_DROP
            ? !r->resource || r->argument || r->bytes.length
            : true)
        return -GB_EINVAL;
    uint32_t n;
    if (ckd_add(&n, GB_IMAGE_REQUEST_HEADER, r->bytes.length))
        return -GB_EOVERFLOW;
    *bytes = n;
    return 0;
}
int gb_image_request_read(struct gb_image_request *out, struct gb_bytes bytes)
{
    if (!out || !bytes.data || bytes.length < GB_IMAGE_REQUEST_HEADER ||
        gb_get_u32(bytes.data + 36))
        return -GB_EPROTO;
    const uint8_t *p = bytes.data;
    struct gb_image_request r = {
        gb_get_u64(p),
        gb_get_u64(p + 8),
        gb_get_u64(p + 16),
        gb_get_u64(p + 24),
        (enum gb_image_command)gb_get_u32(p + 32),
        {p + GB_IMAGE_REQUEST_HEADER, bytes.length - GB_IMAGE_REQUEST_HEADER}};
    uint32_t n;
    if (gb_image_request_size(&r, &n))
        return -GB_EPROTO;
    *out = r;
    return 0;
}
void gb_image_request_header(uint8_t out[GB_IMAGE_REQUEST_HEADER], const struct gb_image_request *r)
{
    gb_put_u64(out, r->capability);
    gb_put_u64(out + 8, r->source);
    gb_put_u64(out + 16, r->resource);
    gb_put_u64(out + 24, r->argument);
    gb_put_u32(out + 32, r->command);
    gb_put_u32(out + 36, 0);
}
int gb_image_result_read(struct gb_image_result *out, struct gb_bytes bytes)
{
    if (!out || !bytes.data || bytes.length != GB_IMAGE_RESULT_BYTES)
        return -GB_EPROTO;
    const uint8_t *p = bytes.data;
    uint32_t command = gb_get_u32(p);
    if (command < GB_IMAGE_BEGIN || command > GB_IMAGE_BEGIN_ENCODED || gb_get_u32(p + 4) ||
        gb_get_u32(p + 28) > (uint32_t)(command == GB_IMAGE_FINISH))
        return -GB_EPROTO;
    *out =
        (struct gb_image_result){(enum gb_image_command)command, gb_get_u64(p + 8),
                                 gb_get_u64(p + 16), gb_get_u32(p + 24), gb_get_u32(p + 28) != 0};
    return 0;
}
void gb_image_result_write(uint8_t out[GB_IMAGE_RESULT_BYTES], const struct gb_image_result *r)
{
    gb_put_u32(out, r->command);
    gb_put_u32(out + 4, 0);
    gb_put_u64(out + 8, r->resource);
    gb_put_u64(out + 16, r->error_offset);
    gb_put_u32(out + 24, r->representation);
    gb_put_u32(out + 28, r->catalog_pressure);
}
