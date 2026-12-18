#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cache.h"
#include <assert.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

static uint64_t now(void)
{
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC_RAW, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static void make_key(char key[GB_WALL_CACHE_NAME], unsigned round)
{
    struct gb_content_id source = {};
    memcpy(source.bytes, &round, sizeof(round));
    gb_wall_cache_key(key, &source, 32, 32, 0, 0);
}
static int scratch(struct gb_wall_cache *cache, char tag)
{
    bool disk;
    int fd = gb_wall_cache_allocate(cache, 4096, &disk);
    assert(fd >= 0 && disk && pwrite(fd, &tag, 1, 0) == 1);
    return fd;
}
struct writer {
    struct gb_wall_cache *cache;
    pthread_barrier_t *gate;
    uint64_t *elapsed;
    unsigned rounds, id;
    int ready, done;
};
static void *writer(void *arg)
{
    struct writer *w = arg;
    for (unsigned i = 0; i < w->rounds; ++i) {
        char key[GB_WALL_CACHE_NAME];
        make_key(key, i);
        if (w->gate) {
            int r = pthread_barrier_wait(w->gate);
            assert(r == 0 || r == PTHREAD_BARRIER_SERIAL_THREAD);
        }
        uint64_t start = now();
        int fd = scratch(w->cache, (char)(w->id + 1));
        if (w->ready >= 0)
            assert(write(w->ready, "R", 1) == 1);
        gb_wall_cache_publish(w->cache, fd, key, 4096);
        assert(!close(fd));
        int hit = gb_wall_cache_read(w->cache, key, 4096);
        char tag = 0;
        assert(hit >= 0 && pread(hit, &tag, 1, 0) == 1 && tag >= 1 && (unsigned)tag <= 8);
        assert(!close(hit));
        if (w->elapsed)
            w->elapsed[i] = now() - start;
        if (w->done >= 0)
            assert(write(w->done, "D", 1) == 1);
    }
    return NULL;
}
int main(int argc, char **argv)
{
    assert(argc == 4 || argc == 6);
    bool shared = !strcmp(argv[3], "mutex"), stalled = !strcmp(argv[2], "stall");
    unsigned workers = stalled ? 1 : (unsigned)atoi(argv[4]),
             rounds = stalled ? 1 : (unsigned)atoi(argv[5]);
    assert(workers && workers <= 8 && rounds > 0);
    struct gb_wall_cache owners[8] = {};
    struct writer writers[8] = {};
    pthread_t threads[8];
    pthread_barrier_t gate;
    assert(!pthread_barrier_init(&gate, NULL, workers));
    int ready[2], done[2], locker = -1;
    assert(!pipe(ready) && !pipe(done));
    for (unsigned i = 0; i < (shared ? 1 : workers); ++i) {
        owners[i].directory = open(argv[1], O_DIRECTORY | O_CLOEXEC);
        owners[i].high = 64u << 20;
        owners[i].low = 48u << 20;
        assert(owners[i].directory >= 0 && !pthread_mutex_init(&owners[i].publish, NULL));
    }
    if (stalled) {
        char key[GB_WALL_CACHE_NAME];
        make_key(key, 0);
        int fd = scratch(owners, 7);
        gb_wall_cache_publish(owners, fd, key, 4096);
        assert(!close(fd));
        if (shared)
            assert(!pthread_mutex_lock(&owners->publish));
        else {
            locker = open(argv[1], O_DIRECTORY | O_CLOEXEC);
            assert(locker >= 0 && !flock(locker, LOCK_EX));
        }
    }
    for (unsigned i = 0; i < workers; ++i) {
        writers[i] = (struct writer){.cache = owners + (shared ? 0 : i),
                                     .gate = stalled ? NULL : &gate,
                                     .elapsed = stalled ? NULL : calloc(rounds, sizeof(uint64_t)),
                                     .rounds = rounds,
                                     .id = i,
                                     .ready = stalled ? ready[1] : -1,
                                     .done = stalled ? done[1] : -1};
        assert(stalled || writers[i].elapsed);
        assert(!pthread_create(threads + i, NULL, writer, writers + i));
    }
    if (stalled) {
        char b;
        assert(read(ready[0], &b, 1) == 1);
        struct pollfd p = {.fd = done[0], .events = POLLIN};
        int completed = poll(&p, 1, 80);
        assert(completed == 0 || completed == 1);
        if (shared)
            assert(!pthread_mutex_unlock(&owners->publish));
        else
            assert(!flock(locker, LOCK_UN) && !close(locker));
        printf("completed-while-%s-held=%d\n", argv[3], completed);
    }
    for (unsigned i = 0; i < workers; ++i) {
        assert(!pthread_join(threads[i], NULL));
        if (!stalled)
            for (unsigned r = 0; r < rounds; ++r)
                printf("%" PRIu64 "\n", writers[i].elapsed[r]);
        free(writers[i].elapsed);
    }
    if (stalled) {
        char key[GB_WALL_CACHE_NAME], tag = 0;
        make_key(key, 0);
        int fd = gb_wall_cache_read(owners, key, 4096);
        assert(fd >= 0 && read(fd, &tag, 1) == 1 && tag == 7 && !close(fd));
    }
    for (unsigned i = 0; i < (shared ? 1 : workers); ++i) {
        gb_wall_cache_finish(&owners[i]);
        assert(!close(owners[i].directory) && !pthread_mutex_destroy(&owners[i].publish));
    }
    assert(!pthread_barrier_destroy(&gate));
    return 0;
}
