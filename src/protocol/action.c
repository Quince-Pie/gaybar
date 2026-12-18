#include "action.h"
#include "error.h"
#include "utf8.h"
#include "worker/wire.h"
#include <string.h>

int gb_action_open(struct gb_action *action, struct gb_bytes image)
{
    if (!action || !image.data || image.length < 4)
        return -GB_EINVAL;
    uintptr_t target = (uintptr_t)action, source = (uintptr_t)image.data;
    if (target >= source ? target - source < image.length : source - target < sizeof(*action))
        return -GB_EINVAL;
    uint32_t name_length = gb_get_u32(image.data);
    if (!name_length || name_length > image.length - 4 || memchr(image.data + 4, 0, name_length) ||
        gb_utf8_portable_prefix(image.data + 4, name_length) != name_length)
        return -GB_EPROTO;
    struct gb_action candidate = {.image = image, .name = {image.data + 4, name_length}};
    int r = gb_config_open(
        &candidate.arguments,
        (struct gb_bytes){image.data + 4 + name_length, image.length - 4 - name_length}, nullptr);
    if (r)
        return r;
    *action = candidate;
    return 0;
}
bool gb_action_result_valid(const struct gb_action_result *result)
{
    return result && result->outcome >= GB_ACTION_SUCCEEDED &&
           result->outcome <= GB_ACTION_NOT_EXECUTED &&
           (result->outcome == GB_ACTION_SUCCEEDED ? !result->status : result->status < 0);
}
int gb_action_result_read(struct gb_action_result *result, struct gb_bytes image)
{
    if (!result || !image.data || image.length != GB_ACTION_RESULT_BYTES)
        return -GB_EPROTO;
    struct gb_action_result candidate = {(enum gb_action_outcome)gb_get_u32(image.data),
                                         (int32_t)gb_get_u32(image.data + 4),
                                         gb_get_u64(image.data + 8)};
    if (!gb_action_result_valid(&candidate))
        return -GB_EPROTO;
    *result = candidate;
    return 0;
}
void gb_action_result_write(uint8_t *output, const struct gb_action_result *result)
{
    gb_put_u32(output, result->outcome);
    gb_put_u32(output + 4, (uint32_t)result->status);
    gb_put_u64(output + 8, result->detail);
}
