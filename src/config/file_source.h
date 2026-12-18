#ifndef GAYBAR_CONFIG_FILE_SOURCE_H
#define GAYBAR_CONFIG_FILE_SOURCE_H
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* Private preparer storage. Regular reads start at offset zero. Streams
 * retain their consuming semantics. The extra byte distinguishes exact quota
 * from excess input even when st_size is zero or a synthetic estimate. */
static int gb_config_read_source(int fd, uint32_t limit, uint8_t **buffer, uint32_t *capacity,
                                 uint32_t *length)
{
    *length = 0;
    int flags = fcntl(fd, F_GETFL);
    struct stat before, after;
    if (flags < 0 || fstat(fd, &before))
        return -errno;
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_PATH))
        return -EACCES;
    bool regular = S_ISREG(before.st_mode);
    uint32_t maximum = limit + 1;
    uint32_t initial = regular && before.st_size > 0 && (uint64_t)before.st_size <= limit
                           ? (uint32_t)before.st_size + 1
                           : 4096;
    if (initial > maximum)
        initial = maximum;
    uint32_t used = 0;
    for (;;) {
        if (*capacity < initial || used == *capacity) {
            uint32_t next = *capacity < initial       ? initial
                            : *capacity > maximum / 2 ? maximum
                                                      : *capacity * 2;
            void *data = realloc(*buffer, next);
            if (!data)
                return -ENOMEM;
            *buffer = data;
            *capacity = next;
        }
        uint32_t end = *capacity < maximum ? *capacity : maximum;
        ssize_t n = regular ? pread(fd, *buffer + used, end - used, used)
                            : read(fd, *buffer + used, end - used);
        if (!n)
            break;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (!regular && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd ready = {.fd = fd, .events = POLLIN};
                if (poll(&ready, 1, -1) >= 0 || errno == EINTR)
                    continue;
            }
            return -errno;
        }
        used += (uint32_t)n;
        if (used > limit)
            return -EFBIG;
    }
    if (regular) {
        if (fstat(fd, &after))
            return -errno;
        if (before.st_size != after.st_size || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
            before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
            before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
            before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
            return -ESTALE;
    }
    *length = used;
    return 0;
}
#endif
