#include "channel.h"
#include "rights.h"
#include <errno.h>
#include <limits.h>
#include <unistd.h>

int gb_child_receive_resource(void *bytes, size_t size, int *descriptor)
{
    if (descriptor)
        *descriptor = -1;
    if (size && !bytes)
        return -EINVAL;
    uint8_t *at = bytes;
    int received = -1, result = 0;
    while (size) {
        uint32_t length = size > INT32_MAX ? INT32_MAX : (uint32_t)size;
        struct gb_rights_receiver receiver;
        gb_rights_prepare(&receiver, at, length, descriptor && received < 0);
        ssize_t n = recvmsg(3, &receiver.message, MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EINTR)
            continue;
        int error = n < 0 ? -errno : 0, fd;
        result = gb_rights_collect(&receiver,
                                   error           ? error
                                   : n > INT32_MAX ? INT32_MAX
                                                   : (int32_t)n,
                                   &fd);
        if (fd >= 0)
            received = fd;
        if (!result && (error || !n || (size_t)n > length))
            result = error ? error : !n ? -ECONNRESET : -EIO;
        if (result)
            break;
        at += n;
        size -= (size_t)n;
    }
    if (result && received >= 0)
        (void)close(received);
    else if (descriptor)
        *descriptor = received;
    return result;
}
