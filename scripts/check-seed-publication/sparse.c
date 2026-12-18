#include "system/publication.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
enum mode {
    real_io,
    short_io,
    dense_only,
    data_only,
    error_hole,
    zero_read,
    zero_write,
    truncate_seed,
    mutate_mapping,
    nonprogress_hole,
    punched_source,
    double_mutation,
    leased_read,
    lease_break
};
static int mode, source, writer, reads, writes;
static bool saw_lease;
static const char *lease_path;
static volatile unsigned char *mapping;
void sparse_mode(int m, int fd, int w, unsigned char *mu)
{
    mode = m;
    source = fd;
    writer = w;
    mapping = mu;
    reads = writes = 0;
}
off_t __real_lseek(int fd, off_t at, int which);
off_t __wrap_lseek(int fd, off_t at, int which)
{
    if (fd == source) {
        if (mode == dense_only) {
            errno = EINVAL;
            return -1;
        }
        if (mode == data_only || mode == error_hole || mode == nonprogress_hole) {
            if (which == SEEK_DATA || mode == nonprogress_hole)
                return at;
            errno = mode == data_only ? EOPNOTSUPP : EIO;
            return -1;
        }
        if (mode == truncate_seed && which == SEEK_DATA && at == 0 && ftruncate(writer, 512) < 0)
            return -1;
    }
    return __real_lseek(fd, at, which);
}
ssize_t __real_pread(int fd, void *buf, size_t size, off_t at);
ssize_t __wrap_pread(int fd, void *buf, size_t size, off_t at)
{
    if (fd == source && (mode == leased_read || mode == lease_break) && !saw_lease) {
        saw_lease = true;
        assert(fcntl(fd, F_GETLEASE) == F_RDLCK);
        if (mode == lease_break) {
            assert(open(lease_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC) == -1);
            assert(errno == EWOULDBLOCK);
        }
    }
    if (fd == source && mode == short_io) {
        if (++reads == 1) {
            errno = EINTR;
            return -1;
        }
        if (size > 3179)
            size = 3179;
    }
    if (mode == zero_read && fd == source)
        return 0;
    if (mode == punched_source && fd == source && at >= 262144 && mapping) {
        if (fallocate(writer, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096) < 0)
            return -1;
        mapping = NULL;
    }
    if (mode == double_mutation && fd == source && mapping) {
        if (at == 0) {
            mapping[262144] = 0;
            mapping[0] = 0;
        }
        if (at == 262144) {
            mapping[0] = 1;
            mapping[262144] = 1;
        }
    }
    if (mode == mutate_mapping && fd == source && at >= 262144 && mapping) {
        mapping[0] = 1;
        mapping[262144] = 1;
        mapping = NULL;
    }
    return __real_pread(fd, buf, size, at);
}
ssize_t __real_pwrite(int fd, const void *buf, size_t size, off_t at);
ssize_t __wrap_pwrite(int fd, const void *buf, size_t size, off_t at)
{
    if (mode == short_io) {
        if (++writes == 1) {
            errno = EINTR;
            return -1;
        }
        if (size > 871)
            size = 871;
    }
    if (mode == zero_write)
        return 0;
    return __real_pwrite(fd, buf, size, at);
}

/* Select the ordinary-file branch even on a reflink-capable host. clone.c checks the
 * complementary real ioctl and its post-clone fallback in a private volume. */
int __wrap_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    assert(request == FICLONE);
    errno = EOPNOTSUPP;
    return -1;
}

int stage(int rd, int wr, int dir, int test, unsigned char *mu, bool *origin, const char *path)
{
    struct gb_pending_file f;
    int r = gb_pending_open(&f, dir);
    if (r)
        return r;
    sparse_mode(test, rd, wr, mu);
    lease_path = path;
    saw_lease = false;
    r = gb_pending_copy_seed(&f, rd, 524288 + 512, origin);
    assert(saw_lease == (test == leased_read || test == lease_break));
    sparse_mode(0, -1, -1, NULL);
    if (!r)
        r = gb_pending_publish(&f, "staged", true);
    gb_pending_discard(&f);
    return r;
}
