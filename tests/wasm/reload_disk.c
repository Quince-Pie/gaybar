#include "module/sdk.h"

static struct gb_module_grant disk;

static int init(const struct gb_module_call *call)
{
    const struct gb_config *config = gb_module_configuration();
    struct gb_config_value value;
    uint32_t id;
    if (gb_config_find(config, 0, GB_BYTES_LITERAL("marker"), &id) ||
        gb_config_get(config, id, &value) || value.kind != GB_CONFIG_STRING ||
        value.text.length != 1)
        return -GB_EINVAL;
    int r = gb_module_grant(call, GB_BYTES_LITERAL("disk"), GB_CAP_BLOCK, &disk);
    struct gb_block_request write = {disk.capability, 0,         1, GB_BLOCK_WRITE,
                                     GB_BLOCK_FUA,    value.text};
    return r ? r : gb_module_block(1, &write);
}

static int events(const struct gb_module_call *call)
{
    struct gb_bytes bytes;
    return call->header.records == 2
               ? gb_module_block_event(&call->records[1], &disk, 1, GB_BLOCK_WRITE, 0, &bytes)
               : -GB_EPROTO;
}

const struct gb_module_hooks gb_module_hooks = {.init = init, .events = events};
