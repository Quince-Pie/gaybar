#include "file_source.h"
#include "prepared.h"
#include "service_wire.h"
#include "worker/channel.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    pid_t parent;
    if (gb_child_parent(argc, argv, &parent) < 0)
        return 70;
    struct gb_worker_header header;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    if (gb_child_bootstrap(parent, &header, prefix, &native) < 0 ||
        gb_get_u32(prefix + 20) != GB_WORKER_CONFIGURATION || gb_get_u64(prefix) ||
        gb_get_u32(prefix + 16) || !native.resource_bytes || native.resource_bytes > SIZE_MAX ||
        gb_get_u32(prefix + 8) < GB_CONFIGURATION_PREFIX ||
        gb_get_u32(prefix + 12) < GB_CONFIGURATION_REPLY)
        return 70;
    header.type = GB_WORKER_READY;
    if (gb_child_reply(&header, nullptr, 0, nullptr) < 0)
        return 70;
    uint64_t epoch = header.epoch, sequence = 0;
    uint8_t *input = nullptr;
    uint32_t capacity = 0;
    int result = 0;
    int resource = -1;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        if (gb_child_receive_resource(encoded, sizeof(encoded), &resource) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length && resource < 0)
            break;
        bool file = header.type == GB_WORKER_RESOURCE;
        if ((file ? resource < 0 || header.length != GB_CONFIGURATION_PREFIX
                  : resource >= 0 || header.type != GB_WORKER_INVOKE) ||
            header.length > gb_get_u32(prefix + 8)) {
            result = 70;
            break;
        }
        if (header.length && (!input || header.length > capacity)) {
            void *grown = malloc(header.length);
            if (!grown) {
                result = 70;
                break;
            }
            free(input);
            input = grown;
            capacity = header.length;
        }
        if (gb_child_receive_resource(input, header.length, nullptr) < 0) {
            result = 70;
            break;
        }
        struct gb_schema_error error = {};
        int fd = -1;
        bool valid_hdr = input && header.length >= GB_CONFIGURATION_PREFIX;
        uint64_t budget = valid_hdr ? gb_get_u64(input) : 0;
        int prepared = !valid_hdr                       ? -EPROTO
                       : !budget                        ? -EINVAL
                       : budget > native.resource_bytes ? -EPERM
                                                        : 0;
        uint32_t length = valid_hdr ? header.length - GB_CONFIGURATION_PREFIX : 0;
        if (file) {
            if (!prepared)
                prepared = gb_config_read_source(resource,
                                                 gb_get_u32(prefix + 8) - GB_CONFIGURATION_PREFIX,
                                                 &input, &capacity, &length);
            (void)close(resource);
            resource = -1;
        }
        if (!prepared)
            prepared = gb_declarations_prepare_file(
                &fd, (struct gb_bytes){file ? input : input + GB_CONFIGURATION_PREFIX, length},
                (size_t)budget, &error);
        uint8_t output[GB_CONFIGURATION_REPLY] = {};
        gb_put_u32(output, sizeof(output) - 4);
        gb_put_u32(output + 4, (uint32_t)prepared);
        gb_put_u32(output + 8, error.start);
        gb_put_u32(output + 12, error.end);
        memcpy(output + 16, error.message, sizeof(error.message));
        gb_put_u32(output + 208, length);
        header.type = prepared ? GB_WORKER_RESULT : GB_WORKER_RESOURCE;
        int sent = prepared ? gb_child_reply(&header, output, sizeof(output), nullptr)
                            : gb_child_reply_resource(&header, output, sizeof(output), fd);
        if (fd >= 0)
            (void)close(fd);
        if (sent < 0) {
            result = 70;
            break;
        }
    }
    if (resource >= 0)
        (void)close(resource);
    free(input);
    (void)close(3);
    return result;
}
