#ifndef GAYBAR_RENDER_ARENA_FD_H
#define GAYBAR_RENDER_ARENA_FD_H
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
static inline int gb_render_arena_size(int fd, uint64_t *size)
{
    struct stat info;
    if (fstat(fd, &info))
        return -errno;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0)
        return -errno;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 ||
        (seals & (F_SEAL_GROW | F_SEAL_SHRINK)) != (F_SEAL_GROW | F_SEAL_SHRINK) ||
        (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) || (flags & O_ACCMODE) != O_RDWR)
        return -EPERM;
    *size = (uint64_t)info.st_size;
    return 0;
}
#endif
