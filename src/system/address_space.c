#include "address_space.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <sys/resource.h>
#include <unistd.h>

int gb_address_space_current(uint64_t *out)
{
    if (!out)
        return -EINVAL;
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    uint64_t pages = 0;
    bool digits = false, complete = false;
    int error = 0;
    while (!complete && !error) {
        char text[64];
        ssize_t size = read(fd, text, sizeof(text));
        if (size < 0) {
            if (errno == EINTR)
                continue;
            error = -errno;
            break;
        }
        if (!size) {
            error = -EPROTO;
            break;
        }
        for (ssize_t at = 0; at < size; ++at) {
            if (text[at] < '0' || text[at] > '9') {
                complete = digits && (text[at] == ' ' || text[at] == '\t');
                if (!complete)
                    error = -EPROTO;
                break;
            }
            digits = true;
            if (ckd_mul(&pages, pages, UINT64_C(10)) ||
                ckd_add(&pages, pages, (uint64_t)(text[at] - '0'))) {
                error = -EOVERFLOW;
                break;
            }
        }
    }
    if (close(fd) < 0 && !error)
        error = -errno;
    if (error)
        return error;
    long page = sysconf(_SC_PAGESIZE);
    uint64_t bytes;
    if (page <= 0)
        return -EIO;
    if (ckd_mul(&bytes, pages, (uint64_t)page))
        return -EOVERFLOW;
    *out = bytes;
    return 0;
}
int gb_address_space_apply(uint64_t requested, struct gb_address_space_limit *out)
{
    if (!requested || requested >= RLIM_INFINITY || !out)
        return -EINVAL;
    struct rlimit inherited;
    if (getrlimit(RLIMIT_AS, &inherited) < 0)
        return -errno;
    uint64_t limit = requested;
    if (inherited.rlim_cur < limit)
        limit = inherited.rlim_cur;
    if (inherited.rlim_max < limit)
        limit = inherited.rlim_max;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return -EIO;
    limit -= limit % (uint64_t)page;
    uint64_t current;
    int r = gb_address_space_current(&current);
    if (r)
        return r;
    if (!limit || current > limit)
        return -ENOSPC;
    struct rlimit capped = {(rlim_t)limit, (rlim_t)limit};
    if (setrlimit(RLIMIT_AS, &capped) < 0)
        return -errno;
    uint64_t after;
    r = gb_address_space_current(&after);
    if (r)
        return r;
    if (after > limit)
        return -ENOSPC;
    *out = (struct gb_address_space_limit){current, limit};
    return 0;
}
