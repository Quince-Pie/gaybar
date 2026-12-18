#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cache.h"
#include <assert.h>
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
    assert(argc == 8);
    unsigned owners = strtoul(argv[2], NULL, 10), pre = strtoul(argv[3], NULL, 10),
             group = strtoul(argv[4], NULL, 10);
    unsigned count = strtoul(argv[5], NULL, 10), saturated = strtoul(argv[6], NULL, 10);
    size_t size = strtoull(argv[7], NULL, 10);
    assert(owners >= 1 && owners <= 8 && group >= 1);
    struct gb_wall_cache c[8] = {};
    for (unsigned j = 0; j < owners; ++j) {
        c[j].directory = open(argv[1], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        assert(c[j].directory >= 0 && !pthread_mutex_init(&c[j].publish, NULL));
        c[j].high = saturated == 2 ? size * 8
                    : saturated    ? pre * 4096 + (size * 32)
                                   : (size_t)512 << 20;
        c[j].low = saturated == 2 ? size * 6
                   : saturated    ? pre * 4096 + (size * 8)
                                  : (size_t)384 << 20;
    }
    for (unsigned i = 0; i < pre; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "v11-previous-%u.rgba", i);
        int fd = openat(c->directory, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && !ftruncate(fd, saturated == 2 ? (off_t)size : 4096));
        struct timespec ts[2] = {{.tv_sec = 2}, {.tv_sec = 2}};
        assert(!futimens(fd, ts));
        close(fd);
    }
    for (unsigned i = 0; i < count; ++i) {
        unsigned id = i / group;
        char name[GB_WALL_CACHE_NAME];
        snprintf(name, sizeof(name), "v11-2a-%x-bbf-0-0-0-0-40-40-0-0.rgba", id + 7);
        struct gb_wall_cache *o = c + i % owners;
        uint64_t t = now();
        bool disk;
        int fd = gb_wall_cache_allocate(o, size, &disk);
        assert(fd >= 0 && disk);
        char *rgba = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        assert(rgba != MAP_FAILED);
        memset(rgba, (id + 11) % 127, size);
        assert(!munmap(rgba, size));
        uint64_t start = now();
        gb_wall_cache_publish(o, fd, name, size);
        uint64_t released = now();
        int hit = gb_wall_cache_read(o, name, size);
        char a, b;
        assert(hit >= 0 && pread(hit, &a, 1, 0) == 1 && pread(hit, &b, 1, size - 1) == 1 &&
               a == b && a == (id + 11) % 127);
        assert(!close(hit) && !close(fd));
        printf("%u,%" PRIu64 ",%" PRIu64 "\n", i, released - start, now() - t);
    }
    uint64_t teardown = now();
    for (unsigned j = 0; j < owners; ++j) {
        gb_wall_cache_finish(c + j);
        assert(!close(c[j].directory) && !pthread_mutex_destroy(&c[j].publish));
    }
    printf("-1,0,%" PRIu64 "\n", now() - teardown);
}
