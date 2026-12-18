#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static void err(const char *what)
{
    perror(what);
    exit(1);
}
static struct stat observe(int fd)
{
    struct stat s;
    if (fstat(fd, &s))
        err("fstat");
    return s;
}
static int eq(struct stat a, struct stat b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
static void test(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s/color.ppm", dir);
    char r[] = "P6\n1 1\n255\n\xff\0\0", b[] = "P6\n1 1\n255\n\0\0\xff";
    size_t n = sizeof r - 1;
    const char *desc[] = {"pwrite", "pwrite+close", "map", "map+msync", "remap+msync"};
    for (int mode = 0; mode < 5; ++mode) {
        int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0)
            err("open");
        if (write(fd, r, n) != (ssize_t)n)
            err("write");
        unsigned char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED)
            err("mmap");
        unsigned same = 0;
        for (int i = 0; i < 4096; ++i) {
            struct stat x = observe(fd);
            char *s = i % 2 ? r : b;
            if (mode < 2) {
                int w = mode == 1 ? open(path, O_WRONLY) : fd;
                if (pwrite(w, s, n, 0) != (ssize_t)n)
                    err("pwrite");
                if (mode == 1 && close(w))
                    err("close");
            } else {
                if (mode == 4) {
                    if (munmap(m, n))
                        err("munmap");
                    m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (m == MAP_FAILED)
                        err("remap");
                }
                memcpy(m, s, n);
                if (mode >= 3 && msync(m, n, MS_SYNC))
                    err("msync");
            }
            struct stat y = observe(fd);
            same += eq(x, y);
            char actual[16];
            if (pread(fd, actual, n, 0) != (ssize_t)n || memcmp(actual, s, n))
                err("pread");
        }
        printf("GENERATIONS %s %s same=%u/4096\n", dir, desc[mode], same);
        if (munmap(m, n) || close(fd))
            err("close");
    }
    int writer = open(path, O_RDWR), reader = open(path, O_RDONLY);
    if (writer < 0 || reader < 0)
        err("open");
    char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, writer, 0);
    if (m == MAP_FAILED)
        err("mmap");
    memcpy(m, r, n);
    struct stat first = observe(reader);
    usleep(25000);
    memcpy(m, b, n);
    if (msync(m, n, MS_SYNC) || munmap(m, n) || fsync(writer) || close(writer))
        err("writer close");
    struct stat last = observe(reader);
    char visible[16];
    if (pread(reader, visible, n, 0) != (ssize_t)n || memcmp(visible, b, n))
        err("pread");
    printf("CLOSED_EDIT %s same=%d blue=%d before=%lld.%09ld after=%lld.%09ld\n", dir,
           eq(first, last), !memcmp(visible, b, n), (long long)first.st_ctim.tv_sec,
           first.st_ctim.tv_nsec, (long long)last.st_ctim.tv_sec, last.st_ctim.tv_nsec);
    if (close(reader) || unlink(path))
        err("cleanup");
}
int main(void)
{
    test("/ram");
    test("/disk");
    return 0;
}
