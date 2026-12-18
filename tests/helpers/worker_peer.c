#include "support.h"
#include "worker/wire.h"

#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static void receive(void *bytes, size_t size)
{
    uint8_t *p = bytes;
    while (size) {
        ssize_t n = read(3, p, size);
        CHECK(n > 0);
        p += n;
        size -= (size_t)n;
    }
}

static void send_bytes(const void *bytes, size_t size, bool fragmented)
{
    const uint8_t *p = bytes;
    while (size) {
        ssize_t n = send(3, p, fragmented ? 1 : size, MSG_NOSIGNAL);
        CHECK(n > 0);
        p += n;
        size -= (size_t)n;
        if (fragmented) {
            struct timespec pause = {.tv_nsec = 100000};
            CHECK(nanosleep(&pause, nullptr) == 0);
        }
    }
}

int main(void)
{
    uint8_t mode, encoded[GB_WORKER_HEADER_BYTES], limits[GB_WORKER_LIMIT_BYTES + 24];
    CHECK(pread(4, &mode, 1, 0) == 1);
    receive(encoded, sizeof(encoded));
    struct gb_worker_header header;
    CHECK(gb_worker_decode(encoded, &header) == 0 && header.type == GB_WORKER_INIT);
    CHECK(header.length == sizeof(limits));
    receive(limits, sizeof(limits));
    header.type = GB_WORKER_READY;
    header.length = 0;
    if (mode == 3)
        ++header.epoch;
    if (mode == 4)
        header.length = UINT32_MAX;
    if (mode == 5)
        header.length = 4;
    gb_worker_encode(encoded, &header);
    if (mode == 7) {
        struct iovec vector = {encoded, sizeof(encoded)};
        alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(sizeof(int))] = {};
        struct msghdr message = {.msg_iov = &vector,
                                 .msg_iovlen = 1,
                                 .msg_control = control,
                                 .msg_controllen = sizeof(control)};
        struct cmsghdr *c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        int module = 4;
        memcpy(CMSG_DATA(c), &module, sizeof(module));
        CHECK(sendmsg(3, &message, MSG_NOSIGNAL) == sizeof(encoded));
        return 0;
    }
    send_bytes(encoded, mode == 2 ? 16 : sizeof(encoded), mode == 6);
    if (mode == 5) {
        uint8_t invalid[] = {1, 0, 0, 0};
        send_bytes(invalid, sizeof(invalid), false);
    }
    if (mode != 6)
        return 0;
    receive(encoded, sizeof(encoded));
    CHECK(gb_worker_decode(encoded, &header) == 0 && header.type == GB_WORKER_INVOKE);
    CHECK(header.length < 100);
    uint8_t body[104];
    gb_put_u32(body, header.length);
    receive(body + 4, header.length);
    header.type = GB_WORKER_RESULT;
    header.length += 4;
    gb_worker_encode(encoded, &header);
    send_bytes(encoded, sizeof(encoded), true);
    send_bytes(body, header.length, true);
    receive(encoded, sizeof(encoded));
    CHECK(gb_worker_decode(encoded, &header) == 0 && header.type == GB_WORKER_STOP);
}
