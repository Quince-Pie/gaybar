#include "net/address.h"
#include "worker/channel.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv)
{
    pid_t parent;
    struct gb_worker_header h;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    if (gb_child_parent(argc, argv, &parent) || gb_child_bootstrap(parent, &h, prefix, &native) ||
        gb_get_u32(prefix + 20) != GB_WORKER_RESOLVER)
        return 70;
    h.type = GB_WORKER_READY;
    if (gb_child_reply(&h, nullptr, 0, nullptr))
        return 70;
    for (;;) {
        uint8_t frame[GB_WORKER_HEADER_BYTES], input[128];
        if (gb_child_receive(frame, sizeof(frame)) || gb_worker_decode(frame, &h))
            return 70;
        if (h.type == GB_WORKER_STOP && !h.length)
            return 0;
        if (h.type != GB_WORKER_INVOKE || h.length < 5 || h.length > sizeof(input) ||
            gb_child_receive(input, h.length))
            return 70;
        uint32_t port = gb_get_u32(input);
        if (input[4] == 'h') {
            if (h.length > 9 && !memcmp(input + 4, "hang:", 5)) {
                char path[128];
                memcpy(path, input + 9, h.length - 9);
                path[h.length - 9] = 0;
                int marker = open(path, O_WRONLY | O_CLOEXEC);
                if (marker < 0 || write(marker, "R", 1) != 1 || close(marker))
                    return 70;
            }
            for (;;)
                pause();
        }
        uint32_t count = input[4] == 'm' ? 64 : 2;
        uint32_t size = GB_LOOKUP_HEADER + count * GB_IP_ADDRESS_BYTES;
        uint8_t *reply = calloc(1, size);
        if (!reply)
            return 70;
        gb_put_u32(reply, size - 4);
        gb_put_u32(reply + 12, count);
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t *p = reply + GB_LOOKUP_HEADER + i * GB_IP_ADDRESS_BYTES;
            p[0] = i + 1 == count ? 6 : 4;
            p[2] = (uint8_t)(port >> 8);
            p[3] = (uint8_t)port;
            if (p[0] == 6)
                p[27] = 1;
            else {
                p[12] = 127;
                p[15] = input[4] == 'r' ? 1 : (uint8_t)(2 + i);
            }
        }
        h.type = GB_WORKER_RESULT;
        int r = gb_child_reply(&h, reply, size, nullptr);
        free(reply);
        if (r)
            return 70;
    }
}
