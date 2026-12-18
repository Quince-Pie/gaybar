#include "syscalls.h"

#include <errno.h>
#include <stdckdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int gb_sys_ring_setup(uint32_t entries, struct io_uring_params *params)
{
    long result = syscall(__NR_io_uring_setup, entries, params);
    return result < 0 ? -errno : (int)result;
}

int gb_sys_ring_enter(int fd, uint32_t submit, uint32_t complete, uint32_t flags,
                      const void *argument, size_t argument_size)
{
    long result =
        syscall(__NR_io_uring_enter, fd, submit, complete, flags, argument, argument_size);
    return result < 0 ? -errno : (int)result;
}

int gb_sys_ring_register(int fd, uint32_t opcode, const void *argument, uint32_t count)
{
    long result = syscall(__NR_io_uring_register, fd, opcode, argument, count);
    return result < 0 ? -errno : (int)result;
}

int gb_sys_monotonic(uint64_t *now_ns)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return -errno;
    if (now.tv_sec < 0 || now.tv_nsec < 0 || now.tv_nsec >= 1'000'000'000)
        return -EIO;
    if (ckd_mul(now_ns, now.tv_sec, 1'000'000'000) || ckd_add(now_ns, *now_ns, now.tv_nsec))
        return -EOVERFLOW;
    return 0;
}
