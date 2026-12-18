#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cache.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static uint64_t now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC_RAW, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
int main(int argc, char **argv)
{
    assert(argc == 6 || argc == 7);
    int group = argc == 7 ? atoi(argv[6]) : 1;
    assert(group >= 1);
    size_t size = strtoull(argv[2], NULL, 10);
    int always = atoi(argv[3]), pre = atoi(argv[4]), count = atoi(argv[5]);
    struct gb_wall_cache c = {.directory = open(argv[1], O_RDONLY | O_DIRECTORY),
                              .high = 512UL << 20,
                              .low = 384UL << 20,
                              .publish = PTHREAD_MUTEX_INITIALIZER};
    assert(c.directory >= 0);
    for (int i = 0; i < pre; i++) {
        char name[GB_WALL_CACHE_NAME];
        struct gb_content_id seed = {.bytes = {1}};
        memcpy(seed.bytes + 1, &i, sizeof(i));
        gb_wall_cache_key(name, &seed, 32, 32, 0, 0);
        int fd = openat(c.directory, name, O_CREAT | O_RDWR | O_EXCL, 0600);
        assert(fd >= 0);
        assert(!ftruncate(fd, 4096));
        close(fd);
    }
    char key[GB_WALL_CACHE_NAME];
    for (int i = 0; i < count; i++) {
        struct gb_content_id source = {.bytes = {2}};
        unsigned group_id = (unsigned)(i / group);
        memcpy(source.bytes + 1, &group_id, sizeof(group_id));
        gb_wall_cache_key(key, &source, 5120, 2880, 0, 0);
        bool disk;
        uint64_t t0 = now();
        int fd = gb_wall_cache_allocate(&c, size, &disk);
        assert(fd >= 0 && disk);
        uint64_t t1 = now();
        unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        assert(p != MAP_FAILED);
        memset(p, (i + 11) % 251, size);
        assert(!munmap(p, size));
        uint64_t t2 = now();
        if (always)
            gb_wall_cache_finish(&c);
        gb_wall_cache_publish(&c, fd, key, size);
        uint64_t t3 = now();
        int hit = gb_wall_cache_read(&c, key, size);
        assert(hit >= 0);
        uint64_t t4 = now();
        unsigned char a, b;
        assert(pread(hit, &a, 1, 0) == 1 && pread(hit, &b, 1, size - 1) == 1 && a == b &&
               a == (i / group * group + 11) % 251);
        close(hit);
        close(fd);
        printf("%d,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", i, size, t1 - t0,
               t2 - t1, t3 - t2, t4 - t3);
        assert(c.bytes <= c.high);
    }
    gb_wall_cache_finish(&c);
    close(c.directory);
}
