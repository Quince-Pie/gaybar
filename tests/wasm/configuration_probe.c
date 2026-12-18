#include "module/sdk.h"
#include <string.h>

static uint64_t signature;
static struct gb_bytes held_text;
static const uint8_t *held_image;

static uint64_t checksum(struct gb_bytes bytes)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < bytes.length; ++i)
        h = (h ^ bytes.data[i]) * UINT64_C(1099511628211);
    return h;
}
static int verify(void)
{
    const struct gb_config *c = gb_module_configuration();
    if (!c || c->image.data != held_image || checksum(c->image) != signature)
        return -GB_EPROTO;
    uint32_t durations;
    if (gb_config_find(c, 0, GB_BYTES_LITERAL("durations"), &durations))
        return -GB_EPROTO;
    static constexpr uint64_t expected[] = {9, UINT64_MAX, 27};
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t id;
        uint64_t value;
        if (gb_config_child(c, durations, i, &id) || gb_config_duration_ns(c, id, &value) ||
            value != expected[i])
            return -GB_EPROTO;
    }
    bool found = !held_text.length;
    for (uint32_t i = 0; i < c->count; ++i) {
        struct gb_config_value v;
        int r = gb_config_get(c, i, &v);
        if (r < 0)
            return r;
        if (v.kind == GB_CONFIG_STRING && v.text.data == held_text.data &&
            v.text.length == held_text.length)
            found = true;
        if (v.kind == GB_CONFIG_TABLE || v.kind == GB_CONFIG_ARRAY) {
            for (uint32_t j = 0; j < v.children.count; ++j) {
                uint32_t id;
                r = gb_config_child(c, i, j, &id);
                if (r < 0 || id <= i)
                    return -GB_EPROTO;
                if (v.kind == GB_CONFIG_TABLE) {
                    struct gb_config_value child;
                    uint32_t again;
                    if (gb_config_get(c, id, &child) || gb_config_find(c, i, child.key, &again) ||
                        again != id)
                        return -GB_EPROTO;
                }
            }
        }
    }
    return found ? 0 : -GB_EPROTO;
}
static int init(const struct gb_module_call *call)
{
    (void)call;
    const struct gb_config *c = gb_module_configuration();
    if (!c)
        return -GB_EPROTO;
    held_image = c->image.data;
    signature = checksum(c->image);
    for (uint32_t i = 0; i < c->count; ++i) {
        struct gb_config_value v;
        if (gb_config_get(c, i, &v))
            return -GB_EPROTO;
        if (v.kind == GB_CONFIG_STRING && v.text.length) {
            held_text = v.text;
            break;
        }
    }
    return verify();
}
static int check(const struct gb_module_call *call)
{
    (void)call;
    return verify();
}
static int save(const struct gb_module_call *call)
{
    (void)call;
    int r = verify();
    if (r < 0)
        return r;
    const struct gb_config *c = gb_module_configuration();
    uint8_t *bytes;
    r = gb_module_record(GB_COMMAND_STATE, 0, c->image.length, &bytes);
    if (!r)
        memcpy(bytes, c->image.data, c->image.length);
    return r;
}
const struct gb_module_hooks gb_module_hooks = {.init = init,
                                                .events = check,
                                                .save = save,
                                                .restore = check,
                                                .shutdown = check,
                                                .step = check};
