#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void gate(void)
{
    const char *read_key = getenv("GB_PROOF_RELEASE"), *write_key = getenv("GB_PROOF_ENTER");
    if (!read_key || !write_key)
        _exit(70);
    char c = 0;
    if (syscall(SYS_write, atoi(write_key), &c, 1) != 1 ||
        syscall(SYS_read, atoi(read_key), &c, 1) != 1)
        _exit(71);
}
static bool capture(int fd)
{
    static bool hit = false;
    const char *dir = getenv("GB_PROOF_DIRECTORY"), *op = getenv("GB_PROOF_BOUNDARY");
    if (hit || fd < 3 || !dir || !op || strcmp(op, "bytes"))
        return false;
    char current[PATH_MAX], linkname[64];
    snprintf(linkname, sizeof(linkname), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(linkname, current, sizeof(current) - 1);
    if (n <= 0)
        return false;
    current[n] = 0;
    size_t l = strlen(dir);
    if (strncmp(current, dir, l) || current[l] != '/')
        return false;
    hit = true;
    gate();
    return getenv("GB_PROOF_EIO") != NULL;
}
ssize_t write(int fd, const void *bytes, size_t size)
{
    if (capture(fd)) {
        errno = EIO;
        return -1;
    }
    return syscall(SYS_write, fd, bytes, size);
}
ssize_t pwrite(int fd, const void *bytes, size_t size, off_t off)
{
    if (capture(fd)) {
        errno = EIO;
        return -1;
    }
    return syscall(SYS_pwrite64, fd, bytes, size, off);
}
static void publishing(const char *to)
{
    static bool hit = false;
    const char *op = getenv("GB_PROOF_BOUNDARY");
    if (!hit && op && !strcmp(op, "disk") && to && !strcmp(to, "workspace.ext4")) {
        hit = true;
        gate();
    }
}
int renameat2(int dir, const char *from, int dfd, const char *to, unsigned flags)
{
    publishing(to);
    return syscall(SYS_renameat2, dir, from, dfd, to, flags);
}
int linkat(int dir, const char *from, int dfd, const char *to, int flags)
{
    publishing(to);
    return syscall(SYS_linkat, dir, from, dfd, to, flags);
}
