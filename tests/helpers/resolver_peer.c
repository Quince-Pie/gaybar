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
        gb_get_u32(prefix + 20) != GB_WORKER_RESOLVER || !getenv("LOCALDOMAIN") ||
        strcmp(getenv("LOCALDOMAIN"), "example.invalid") || !getenv("RES_OPTIONS") ||
        strcmp(getenv("RES_OPTIONS"), "attempts:1") || !getenv("HOSTALIASES") ||
        strcmp(getenv("HOSTALIASES"), "/unused/gaybar-aliases") ||
        getenv("GAYBAR_RESOLVER_UNRELATED"))
        return 70;
    h.type = GB_WORKER_READY;
    if (gb_child_reply(&h, nullptr, 0, nullptr))
        return 70;
    uint8_t wire[GB_WORKER_HEADER_BYTES];
    if (gb_child_receive(wire, sizeof(wire)) || gb_worker_decode(wire, &h) || h.length != 5)
        return 70;
    uint8_t request[5];
    if (gb_child_receive(request, sizeof(request)))
        return 70;
    if (request[4] == 'h')
        for (;;)
            pause();
    if (request[4] == 'e')
        return 70;
    uint8_t reply[16] = {};
    gb_put_u32(reply, 12);
    /* Well-framed but contradictory: success has no address. */
    h.type = GB_WORKER_RESULT;
    if (request[4] == 'r') {
        h.type = GB_WORKER_RESOURCE;
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || gb_child_reply_resource(&h, reply, sizeof(reply), fd))
            return 70;
        (void)close(fd);
        for (;;)
            pause();
    }
    if (gb_child_reply(&h, reply, sizeof(reply), nullptr))
        return 70;
    for (;;)
        pause();
}
