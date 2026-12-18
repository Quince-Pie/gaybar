#include "system/publication.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
static int writer, clones, punches, scenario;
int __real_ioctl(int, unsigned long, ...);
int __wrap_ioctl(int fd, unsigned long key, ...)
{
    assert(key == FICLONE);
    va_list args;
    va_start(args, key);
    int src = va_arg(args, int);
    va_end(args);
    int r = __real_ioctl(fd, key, src);
    if (r == 0) {
        ++clones;
        const unsigned char altered = 0xa5;
        assert(pwrite(writer, &altered, 1, 0) == 1);
    }
    return r;
}
int __real_fallocate(int, int, off_t, off_t);
int __wrap_fallocate(int fd, int mode, off_t at, off_t bytes)
{
    ++punches;
    if (scenario == 1) {
        errno = EOPNOTSUPP;
        return -1;
    }
    return __real_fallocate(fd, mode, at, bytes);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    int directory = open(argv[1], O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    assert(directory >= 0);
    size_t size = 4 * 1024 * 1024 + 512;
    unsigned char *original = calloc(1, size), *copied = malloc(size);
    assert(original && copied);
    original[0] = 0x25;
    original[1024 * 1024 + 9] = 0x41;
    original[size - 1] = 0x17;
    for (scenario = 0; scenario < 2; ++scenario) {
        writer = openat(directory, "src", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        assert(writer >= 0 && write(writer, original, size) == (ssize_t)size && fsync(writer) == 0);
        int rd = openat(directory, "src", O_RDONLY | O_CLOEXEC);
        struct stat src;
        assert(rd >= 0 && fstat(rd, &src) == 0 && src.st_blocks * 512 > (off_t)(size / 2));
        struct gb_pending_file file;
        assert(gb_pending_open(&file, directory) == 0);
        struct stat tmp;
        assert(fstat(file.fd, &tmp) == 0);
        bool source_error = true;
        clones = 0;
        punches = 0;
        int rc = gb_pending_copy_seed(&file, rd, size, &source_error);
        struct stat staged;
        assert(fstat(file.fd, &staged) == 0);
        printf("COW scenario=%d copy=%d same_inode=%d clone=%d punch_calls=%d source_blocks=%llu "
               "stage_blocks=%llu\n",
               scenario, rc, tmp.st_ino == staged.st_ino, clones, punches,
               (unsigned long long)src.st_blocks, (unsigned long long)staged.st_blocks);
        fflush(stdout);
        assert(rc == 0 && !source_error && clones == 1 && punches >= 1 &&
               !!(tmp.st_ino != staged.st_ino) == !!scenario);
        assert(staged.st_blocks * 512 <= 4 * 4096 && staged.st_size == (off_t)size);
        assert(pread(file.fd, copied, size, 0) == (ssize_t)size && !memcmp(copied, original, size));
        unsigned char live = 0;
        assert(pread(rd, &live, 1, 0) == 1 && live == 0xa5);
        assert(lseek(file.fd, 4096, SEEK_DATA) == 1024 * 1024);
        assert(gb_pending_sync(&file) == 0 && gb_pending_publish(&file, "winner", true) == 0 &&
               gb_directory_sync(directory) == 0);
        gb_pending_discard(&file);
        close(rd);
        close(writer);
    }
    free(original);
    free(copied);
    close(directory);
    puts("SEED_CLONE_OK");
}
