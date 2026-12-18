#include "channel.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

int gb_child_receive(void *bytes, size_t size)
{
    uint8_t *position = bytes;
    while (size) {
        ssize_t n = read(3, position, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return -ECONNRESET;
        position += n;
        size -= (size_t)n;
    }
    return 0;
}

static int transmit(const void *bytes, size_t size)
{
    const uint8_t *position = bytes;
    while (size) {
        ssize_t n = send(3, position, size, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return -EIO;
        position += n;
        size -= (size_t)n;
    }
    return 0;
}

int gb_child_reply(struct gb_worker_header *header, const uint8_t *output, uint32_t length,
                   const struct gb_wasm_error *error)
{
    uint8_t diagnostic[264];
    if (header->status < 0) {
        gb_put_u32(diagnostic, error->stage);
        gb_put_u32(diagnostic + 4, (uint32_t)error->guest_status);
        size_t detail_length = strnlen(error->detail, sizeof(error->detail) - 1);
        memcpy(diagnostic + 8, error->detail, detail_length);
        length = 8 + (uint32_t)detail_length;
        output = diagnostic;
    }
    header->length = length;
    uint8_t encoded[GB_WORKER_HEADER_BYTES];
    gb_worker_encode(encoded, header);
    int result = transmit(encoded, sizeof(encoded));
    if (!result && length)
        result = transmit(output, length);
    return result;
}
int gb_child_reply_resource(struct gb_worker_header *header, const uint8_t *output, uint32_t length,
                            int descriptor)
{
    if (!header || descriptor < 0 || (length && !output) || header->status ||
        header->type != GB_WORKER_RESOURCE)
        return -EINVAL;
    header->length = length;
    uint8_t encoded[GB_WORKER_HEADER_BYTES];
    gb_worker_encode(encoded, header);
    struct iovec vector = {encoded, sizeof(encoded)};
    alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(sizeof(descriptor))] = {};
    struct msghdr message = {.msg_iov = &vector,
                             .msg_iovlen = 1,
                             .msg_control = control,
                             .msg_controllen = sizeof(control)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&message);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(descriptor));
    memcpy(CMSG_DATA(c), &descriptor, sizeof(descriptor));
    ssize_t sent;
    do {
        sent = sendmsg(3, &message, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent < 0)
        return -errno;
    if (!sent || (size_t)sent > sizeof(encoded))
        return -EIO;
    /* Any positive send installed the queued reference exactly once. A short
     * header continues without attaching another descriptor. */
    int result = transmit(encoded + sent, sizeof(encoded) - (size_t)sent);
    return result < 0 ? result : length ? transmit(output, length) : 0;
}

int gb_child_source(int fd, uint8_t **bytes, size_t *size)
{
    *bytes = nullptr;
    *size = 0;
    struct stat before, after;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fstat(fd, &before) < 0)
        return -errno;
    if ((flags & O_ACCMODE) != O_RDONLY || !S_ISREG(before.st_mode) || before.st_size < 8 ||
        (uint64_t)before.st_size > UINT32_MAX)
        return -ENOEXEC;
    *size = (size_t)before.st_size;
    *bytes = malloc(*size);
    if (!*bytes)
        return -ENOMEM;
    size_t position = 0;
    while (position < *size) {
        ssize_t n = pread(fd, *bytes + position, *size - position, (off_t)position);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return -ENOEXEC;
        position += (size_t)n;
    }
    if (fstat(fd, &after) < 0)
        return -errno;
    if (before.st_size != after.st_size || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
        return -EAGAIN;
    return 0;
}

int gb_child_parent(int argc, char **argv, pid_t *parent)
{
    if (argc != 2 || !parent)
        return -EINVAL;
    char *end;
    errno = 0;
    long value = strtol(argv[1], &end, 10);
    if (errno || *end || end == argv[1] || value <= 0 || value > INT_MAX)
        return -EINVAL;
    *parent = (pid_t)value;
    return 0;
}

int gb_child_bootstrap(pid_t parent, struct gb_worker_header *header,
                       uint8_t bytes[GB_WORKER_LIMIT_BYTES], struct gb_native_limits *native)
{
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) < 0)
        return -errno;
    /* Detect death before PR_SET_PDEATHSIG, including adoption by a subreaper
     * whose PID is not 1. The expected parent comes from the native spawn call. */
    if (getppid() != parent)
        return -ECHILD;
    struct rlimit core_limit = {};
    if (setrlimit(RLIMIT_CORE, &core_limit) < 0)
        return -errno;
    uint8_t encoded[GB_WORKER_HEADER_BYTES];
    if (gb_child_receive(encoded, sizeof(encoded)) < 0 || gb_worker_decode(encoded, header) < 0 ||
        header->type != GB_WORKER_INIT || header->sequence || header->status || !header->epoch ||
        (header->length < GB_WORKER_LIMIT_BYTES || header->length > GB_WORKER_LIMIT_BYTES + 32) ||
        gb_child_receive(bytes, GB_WORKER_LIMIT_BYTES) < 0)
        return -EPROTO;
    *native = (struct gb_native_limits){0};
    uint32_t kind = gb_get_u32(bytes + 20);
    uint32_t extension = gb_worker_extension(kind);
    if ((kind > GB_WORKER_RENDERER && !gb_worker_control_only(kind) && kind != GB_WORKER_GROUP) ||
        header->length != GB_WORKER_LIMIT_BYTES + extension)
        return -EPROTO;
    if (extension) {
        uint8_t extra[32] = {0};
        int result = gb_child_receive(extra, extension);
        if (result < 0)
            return result;
        *native = (struct gb_native_limits){gb_get_u64(extra), gb_get_u64(extra + 8),
                                            gb_get_u64(extra + 16), gb_get_u64(extra + 24)};
    }
    return 0;
}
int gb_child_hello(pid_t parent, struct gb_worker_header *header, struct gb_wasm_limits *limits,
                   enum gb_worker_image *image, bool *source_receipt)
{
    uint8_t bytes[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    int result = gb_child_bootstrap(parent, header, bytes, &native);
    uint32_t kind = result < 0 ? 0 : gb_get_u32(bytes + 20);
    if (result < 0 || (kind > GB_WORKER_COMPILER && kind != GB_WORKER_GROUP))
        return result < 0 ? result : -EPROTO;
    *limits = (struct gb_wasm_limits){.stack_bytes = gb_get_u32(bytes),
                                      .max_memory_pages = gb_get_u32(bytes + 4),
                                      .max_input_bytes = gb_get_u32(bytes + 8),
                                      .max_output_bytes = gb_get_u32(bytes + 12),
                                      .capabilities = gb_get_u32(bytes + 16),
                                      .address_bytes = native.resource_bytes,
                                      .icu_bytes = native.scene_bytes,
                                      .calendar_work = (uint32_t)native.workspace_bytes};
    if (native.workspace_bytes > UINT32_MAX)
        return -EPROTO;
    if (limits->capabilities & GB_WASM_CAP_CALENDAR)
        limits->calendar_epoch = header->epoch;
    if (kind == GB_WORKER_COMPILER) {
        if (!source_receipt || native.image_bytes > 1)
            return -EPROTO;
        *source_receipt = native.image_bytes != 0;
    }
    *image = (enum gb_worker_image)kind;
    return 0;
}
