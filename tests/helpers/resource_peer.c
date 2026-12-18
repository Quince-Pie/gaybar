#include "support.h"
#include "worker/channel.h"
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static void send_bytes(const void *bytes, size_t length)
{
    const uint8_t *p = bytes;
    while (length) {
        ssize_t n = send(3, p, length, MSG_NOSIGNAL);
        CHECK(n > 0);
        p += n;
        length -= (size_t)n;
    }
}
static void send_rights(const void *bytes, size_t length, int fd, unsigned count)
{
    alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))] = {};
    struct iovec vector = {(void *)bytes, length};
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control,
                             .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *c = CMSG_FIRSTHDR(&message);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(count * sizeof(int));
    for (unsigned i = 0; i < count; ++i)
        memcpy(CMSG_DATA(c) + i * sizeof(fd), &fd, sizeof(fd));
    ssize_t n = sendmsg(3, &message, MSG_NOSIGNAL);
    CHECK(n > 0 && (size_t)n <= length);
    send_bytes((const uint8_t *)bytes + n, length - (size_t)n);
}
int main(int argc, char **argv)
{
    pid_t parent;
    struct gb_worker_header header;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    CHECK(gb_child_parent(argc, argv, &parent) == 0 &&
          gb_child_bootstrap(parent, &header, prefix, &native) == 0);
    CHECK(gb_get_u32(prefix + 20) == GB_WORKER_PREPARER && native.resource_bytes &&
          !gb_get_u64(prefix) && !gb_get_u32(prefix + 16) && fcntl(4, F_GETFD) == -1 &&
          errno == EBADF);
    header.type = GB_WORKER_READY;
    CHECK(gb_child_reply(&header, nullptr, 0, nullptr) == 0);
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES], mode;
        CHECK(gb_child_receive(encoded, sizeof(encoded)) == 0 &&
              gb_worker_decode(encoded, &header) == 0);
        if (header.type == GB_WORKER_STOP)
            return 0;
        CHECK(header.type == GB_WORKER_INVOKE && header.length >= 1 &&
              gb_child_receive(&mode, 1) == 0);
        CHECK(mode == 12 || header.length == 1);
        int fd = memfd_create("worker-resource", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
        CHECK(fd >= 0 && write(fd, "lease", 5) == 5 &&
              fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ==
                  0);
        uint8_t body[] = {5, 0, 0, 0, 'l', 'e', 'a', 's', 'e'};
        header.type = GB_WORKER_RESOURCE;
        header.length = sizeof(body);
        if (mode == 9)
            ++header.sequence;
        if (mode == 2)
            header.type = GB_WORKER_RESULT;
        if (mode == 4)
            body[0] = 6; /* The whole record list must reject before publication. */
        gb_worker_encode(encoded, &header);
        if (mode == 0 || mode == 6 || mode == 12) {
            CHECK(gb_child_reply_resource(&header, body, sizeof(body), fd) == 0);
            CHECK(close(fd) == 0);
            if (mode == 6)
                return 0;
            if (mode == 12)
                for (;;)
                    pause(); /* Reply early without reading the rest of the input. */
            continue;
        }
        if (mode == 1 || mode == 7) {
            send_rights(encoded, 16, fd, 1);
            CHECK(close(fd) == 0);
            if (mode == 1)
                return 0;
            for (;;)
                pause();
        }
        if (mode == 8) {
            send_rights(encoded, 16, fd, 1);
            struct timespec delay = {.tv_nsec = 5'000'000};
            CHECK(nanosleep(&delay, nullptr) == 0);
            send_rights(encoded + 16, 16, fd, 1);
        } else if (mode == 5 || mode == 10)
            send_bytes(encoded, sizeof(encoded));
        else
            send_rights(encoded, sizeof(encoded), fd, mode == 3 ? 2 : mode == 11 ? 4 : 1);
        if (mode == 10)
            send_rights(body, sizeof(body), fd, 1);
        else
            send_bytes(body, sizeof(body));
        CHECK(close(fd) == 0);
        if (mode != 10)
            return 0;
    }
}
