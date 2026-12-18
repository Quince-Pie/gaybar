#include "rights.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

void gb_rights_prepare(struct gb_rights_receiver *r, void *bytes, uint32_t length, bool accept)
{
    memset(r->control, 0, sizeof(r->control));
    r->vector = (struct iovec){bytes, length};
    r->message = (struct msghdr){.msg_iov = &r->vector,
                                 .msg_iovlen = 1,
                                 .msg_control = accept ? r->control : nullptr,
                                 .msg_controllen = accept ? sizeof(r->control) : 0};
}
int gb_rights_collect(struct gb_rights_receiver *r, int32_t result, int *descriptor)
{
    if (!r || !descriptor)
        return -EINVAL;
    *descriptor = -1;
    size_t used = r->message.msg_controllen;
    r->message.msg_controllen = 0; /* Consume once; a later call cannot double-close. */
    if (result < 0)
        return 0;
    enum { capacity = (sizeof(r->control) - CMSG_LEN(0)) / sizeof(int) };
    static_assert(capacity >= 1);
    int descriptors[capacity];
    unsigned count = 0;
    int error = r->message.msg_flags & (MSG_CTRUNC | MSG_TRUNC) ? -EMSGSIZE : 0;
    if ((r->message.msg_flags & MSG_CTRUNC) && !r->message.msg_control)
        error = -EPROTO;
    if (used > sizeof(r->control)) {
        used = sizeof(r->control);
        error = -EPROTO;
    }
    for (size_t offset = 0; used - offset >= sizeof(struct cmsghdr);) {
        struct cmsghdr c;
        memcpy(&c, r->control + offset, sizeof(c));
        if (c.cmsg_len < CMSG_LEN(0) || c.cmsg_len > used - offset) {
            error = -EPROTO;
            break;
        }
        /* Linux 6.18 include/linux/socket.h: SCM_PIDFD is 0x04. It is not
         * enabled on worker sockets, but an unexpected installed pidfd must
         * still be closed rather than mistaken for an ordinary byte payload. */
        bool rights = c.cmsg_level == SOL_SOCKET && c.cmsg_type == SCM_RIGHTS;
        bool pidfd = c.cmsg_level == SOL_SOCKET && c.cmsg_type == 0x04;
        if (rights || pidfd) {
            size_t bytes = c.cmsg_len - CMSG_LEN(0);
            if (bytes % sizeof(int) || !bytes || pidfd)
                error = -EPROTO;
            for (size_t i = 0; i < bytes / sizeof(int); ++i) {
                int fd;
                memcpy(&fd, r->control + offset + CMSG_LEN(0) + i * sizeof(fd), sizeof(fd));
                bool duplicate = false;
                for (unsigned j = 0; j < count; ++j)
                    duplicate |= descriptors[j] == fd;
                if (fd < 0 || duplicate) {
                    error = -EPROTO;
                    continue;
                }
                if (count == capacity) {
                    (void)close(fd);
                    error = -EPROTO;
                } else
                    descriptors[count++] = fd;
            }
        } else
            error = -EPROTO;
        size_t step = CMSG_ALIGN(c.cmsg_len);
        if (step > used - offset)
            break; /* The last cmsg need not include its alignment padding. */
        offset += step;
    }
    if (count > 1 && !error)
        error = -EPROTO;
    if (error) {
        for (unsigned i = 0; i < count; ++i)
            (void)close(descriptors[i]);
        return error;
    }
    if (count)
        *descriptor = descriptors[0];
    return 0;
}
