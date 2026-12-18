#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "source/content.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

enum { size = 1 << 20, boundary = 256 << 10 };
static unsigned char *mapping;
static int observed = -1, mode;
extern ssize_t __real_pread(int, void *, size_t, off_t);
ssize_t __wrap_pread(int fd, void *data, size_t length, off_t offset)
{
    if (fd == observed && offset >= boundary && mode) {
        int use = mode;
        mode = 0;
        if (use == 1) {
            memset(mapping, 'b', size);
        } else {
            errno = EIO;
            return -1;
        }
    }
    return __real_pread(fd, data, length, offset);
}
static void require(bool ok, const char *why)
{
    if (!ok) {
        fprintf(stderr, "failed %s (%d %s)\n", why, errno, strerror(errno));
        exit(1);
    }
}
static int fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    require(d != NULL, "fd table");
    int count = 0;
    while (readdir(d))
        ++count;
    closedir(d);
    return count;
}
int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    int dir = open(argv[2], O_DIRECTORY | O_CLOEXEC);
    int healthy = open(argv[3], O_DIRECTORY | O_CLOEXEC);
    int file = open(argv[1], O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    require(dir >= 0 && healthy >= 0 && file >= 0 && ftruncate(file, size) == 0,
            "private raw file");
    mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    require(mapping != MAP_FAILED, "writer map");
    memset(mapping, 'a', size);
    require(msync(mapping, size, MS_SYNC) == 0, "msync");
    observed = open(argv[1], O_RDONLY | O_CLOEXEC);
    require(observed >= 0, "source");
    struct gb_content_id untouched, sentinel;
    memset(&sentinel, 0x69, sizeof(sentinel));
    memset(&untouched, 0x69, sizeof(untouched));
    int before = fd_count();
    struct rlimit old, limit;
    require(getrlimit(RLIMIT_FSIZE, &old) == 0, "resource limit");
    limit = old;
    limit.rlim_cur = size - 1;
    require(setrlimit(RLIMIT_FSIZE, &limit) == 0, "resource limit lower");
    require(gb_content_snapshot(observed, healthy, UINT64_MAX, &untouched) == -EFBIG &&
                !memcmp(&untouched, &sentinel, sizeof(untouched)),
            "file-size limit preserves identity");
    require(setrlimit(RLIMIT_FSIZE, &old) == 0, "restore resource limit");
    mode = 2;
    require(gb_content_snapshot(observed, healthy, UINT64_MAX, &untouched) == -EIO &&
                !memcmp(&untouched, &sentinel, sizeof(untouched)) && fd_count() == before,
            "middle I/O failure unwinds descriptors and output");
    mode = 1;
    struct gb_content_id snapshot_id = sentinel, actual_id;
    int snap = gb_content_snapshot(observed, healthy, UINT64_MAX, &snapshot_id);
    unsigned long backing = 0;
    if (snap >= 0) {
        struct statfs fs;
        require(fstatfs(snap, &fs) == 0, "filesystem");
        backing = (unsigned long)fs.f_type;
        unsigned char *bytes = mmap(NULL, size, PROT_READ, MAP_PRIVATE, snap, 0);
        require(bytes != MAP_FAILED, "snapshot map");
        gb_content_memory(bytes, size, &actual_id);
        require(!memcmp(&actual_id, &snapshot_id, sizeof(snapshot_id)) && bytes[0] == 'a' &&
                    bytes[size - 1] == 'b',
                "captured epoch identifies actual copied bytes");
        munmap(bytes, size);
        close(snap);
    } else {
        require(snap == -ESTALE && !memcmp(&snapshot_id, &sentinel, sizeof(sentinel)),
                "stale capture preserves identity");
    }
    memset(mapping, 'b', size);
    snap = gb_content_snapshot(observed, dir, UINT64_MAX, &snapshot_id);
    require(snap >= 0, "successful full-disk alternate");
    struct statfs fs;
    struct stat st;
    require(fstatfs(snap, &fs) == 0 && fstat(snap, &st) == 0 && !st.st_nlink, "private disk");
    gb_content_memory(mapping, size, &actual_id);
    require(!memcmp(&actual_id, &snapshot_id, sizeof(actual_id)), "fallback contents");
    close(snap);
    require(fd_count() == before, "no leaked descriptors");
    printf("SOURCE_FAULTS read_error=preserved rlimit=EFBIG epoch_fs=%lx alternate_fs=%lx "
           "fds=stable\n",
           backing, (unsigned long)fs.f_type);
    munmap(mapping, size);
    close(observed);
    close(file);
    close(dir);
    close(healthy);
    unlink(argv[1]);
    return fs.f_type == BTRFS_SUPER_MAGIC ? 0 : 3;
}
