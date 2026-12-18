#include "lookup.h"
#include "worker/channel.h"
#include <errno.h>
#include <stdlib.h>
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
        gb_get_u32(prefix + 20) != GB_WORKER_RESOLVER || gb_get_u64(prefix) ||
        gb_get_u32(prefix + 16) || !native.resource_bytes || native.resource_bytes > SIZE_MAX ||
        gb_get_u32(prefix + 8) < 5 ||
        gb_get_u32(prefix + 12) < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES)
        return 70;
    header.type = GB_WORKER_READY;
    if (gb_child_reply(&header, nullptr, 0, nullptr) < 0)
        return 70;
    uint64_t epoch = header.epoch, sequence = 0;
    int result = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        if (gb_child_receive(encoded, sizeof(encoded)) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length)
            break;
        if (header.type != GB_WORKER_INVOKE || header.length < 5 ||
            header.length > gb_get_u32(prefix + 8)) {
            result = 70;
            break;
        }
        int status = header.length >= native.resource_bytes ? -ENOSPC : 0;
        uint8_t *input = !status ? malloc(header.length) : nullptr;
        if (!status && !input)
            status = -ENOMEM;
        int received = 0;
        if (input)
            received = gb_child_receive(input, header.length);
        else {
            /* Reject before allocating outside the quota. Consume the request
             * in fixed stack scratch so the next frame keeps its identity. */
            uint8_t discard[4096];
            for (uint32_t left = header.length; left && !received;) {
                uint32_t part = left < sizeof(discard) ? left : sizeof(discard);
                received = gb_child_receive(discard, part);
                left -= part;
            }
        }
        if (received < 0) {
            free(input);
            result = 70;
            break;
        }
        struct gb_lookup_reply reply = {};
        int gai = 0;
        if (!status) {
            uint32_t port = gb_get_u32(input);
            status = !port || port > UINT16_MAX
                         ? -EINVAL
                         : gb_lookup((struct gb_bytes){input + 4, header.length - 4},
                                     (uint16_t)port, (size_t)native.resource_bytes - header.length,
                                     gb_get_u32(prefix + 12), &reply, &gai);
        }
        free(input);
        uint8_t error[GB_LOOKUP_HEADER] = {};
        gb_put_u32(error, sizeof(error) - 4);
        gb_put_u32(error + 4, (uint32_t)status);
        gb_put_u32(error + 8, (uint32_t)gai);
        header.type = GB_WORKER_RESULT;
        int sent = gb_child_reply(&header, status ? error : reply.bytes,
                                  status ? sizeof(error) : reply.length, nullptr);
        gb_lookup_destroy(&reply);
        if (sent < 0) {
            result = 70;
            break;
        }
    }
    (void)close(3);
    return result;
}
