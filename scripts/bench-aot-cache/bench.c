#include "fixture.h"
#include <inttypes.h>
#include <sched.h>

static uint64_t raw_time(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC_RAW, &t));
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static void remove_if_exists(int dir, const char *name)
{
    assert(!unlinkat(dir, name, 0) || errno == ENOENT);
}
static void table_name(unsigned index, char name[69])
{
    uint8_t key[32] = {};
    key[0] = 0xbb;
    key[4] = index >> 24;
    key[5] = index >> 16;
    key[6] = index >> 8;
    key[7] = index;
    gb_artifact_name(key, name);
}
static void create_rows(int dir, unsigned begin, unsigned end)
{
    for (unsigned i = begin; i < end; i++) {
        char name[69];
        table_name(i, name);
        int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0400);
        assert(fd >= 0 && !ftruncate(fd, 4096));
        struct timespec t[2] = {{.tv_sec = 1 + (time_t)i}, {.tv_sec = 1 + (time_t)i}};
        assert(!futimens(fd, t) && !close(fd));
    }
}
static void remove_rows(int dir, unsigned end)
{
    for (unsigned i = 0; i < end; ++i) {
        char name[69];
        table_name(i, name);
        assert(!unlinkat(dir, name, 0));
    }
}
static void touch_output(int dir, unsigned n, unsigned victims)
{
    struct stat info;
    if (victims) {
        char name[69];
        table_name(0, name);
        assert(fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    }
    if (victims < n) {
        char name[69];
        table_name(victims, name);
        assert(!fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW));
    }
}
static void bench_scan(int dir, unsigned n, unsigned victims, unsigned reps)
{
    create_rows(dir, 0, n);
    for (unsigned rep = 0; rep < reps + 2; rep++) {
        uint64_t files = 0, bytes = 0, b = raw_time();
        int r = gb_cache_evict(dir, 4096ull * (n - victims), nullptr, &files, &bytes);
        uint64_t e = raw_time() - b;
        assert(!r && files == victims && bytes == 4096ull * victims);
        touch_output(dir, n, victims);
        if (rep >= 2)
            printf("%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", e, e, bytes);
        create_rows(dir, 0, victims);
    }
    for (unsigned i = 0; i < n; i++) {
        char name[69];
        table_name(i, name);
        assert(!unlinkat(dir, name, 0));
    }
}
static void bench_one(int dir, const char *mode, unsigned size, unsigned reps)
{
    struct gb_artifact_identity id;
    int a = fixture_artifact(330, size, 42, &id), after = fixture_artifact(330, size, 69, &id);
    char name[69];
    gb_artifact_name(id.key, name);
    assert(!gb_cache_publish(dir, &id, a));
    bool pipeline = !strcmp(mode, "pipeline");
    bool cold = pipeline || !strcmp(mode, "cold"), warm = !strcmp(mode, "warm");
    if (pipeline)
        create_rows(dir, 0, 31);
    for (unsigned rep = 0; rep < reps + 2; rep++) {
        if (cold)
            remove_if_exists(dir, name);
        int dst = warm ? snapshot_fd() : -1;
        uint64_t b = raw_time();
        int r = warm ? gb_cache_restore(dir, &id, dst)
                     : gb_cache_publish(dir, &id, (rep & 1) ? after : a);
        if (!r && pipeline)
            r = gb_cache_evict(dir, GB_CACHE_DEFAULT_MAX_BYTES, &id, nullptr, nullptr);
        uint64_t e = raw_time() - b;
        assert(r == (warm ? 1 : 0));
        if (warm) {
            struct stat info;
            assert(!fstat(dst, &info) && info.st_size >= (off_t)size && !close(dst));
        }
        if (rep >= 2)
            printf("%" PRIu64 ",%" PRIu64 ",%u\n", e, e, size);
    }
    if (pipeline)
        remove_rows(dir, 31);
    assert(restore_marker(dir, &id) > 0 && !unlinkat(dir, name, 0) && !close(a) && !close(after));
}
static void transfer(int fd, void *bytes, size_t n, bool writing)
{
    size_t done = 0;
    while (done < n) {
        ssize_t count = writing ? write(fd, (char *)bytes + done, n - done)
                                : read(fd, (char *)bytes + done, n - done);
        if (count < 0 && errno == EINTR)
            continue;
        assert(count > 0);
        done += (size_t)count;
    }
}
static void bench_multi(int dir, const char *mode, unsigned n, unsigned reps, const char *cpulist)
{
    enum { WORKERS = 4 };
    bool pipeline = !strcmp(mode, "parallel-pipeline");
    bool cold = pipeline || !strcmp(mode, "parallel-cold"), same = !strcmp(mode, "parallel-same"),
         scan = !strcmp(mode, "parallel-scan");
    struct gb_artifact_identity ids[WORKERS];
    int fds[WORKERS], to_child[WORKERS][2], from_child[WORKERS][2];
    char names[WORKERS][69];
    pid_t children[WORKERS];
    unsigned cores[WORKERS];
    assert(sscanf(cpulist, "%u,%u,%u,%u", &cores[0], &cores[1], &cores[2], &cores[3]) == WORKERS);
    if (scan)
        create_rows(dir, 0, n);
    if (pipeline)
        create_rows(dir, 0, 31);
    for (unsigned i = 0; i < WORKERS; i++) {
        fds[i] = fixture_artifact(same ? 20 : 20 + i, scan ? 4096 : n, 60 + i, &ids[i]);
        gb_artifact_name(ids[i].key, names[i]);
        if (!cold && !scan)
            assert(!gb_cache_publish(dir, &ids[i], fds[i]));
        assert(!pipe2(to_child[i], O_CLOEXEC) && !pipe2(from_child[i], O_CLOEXEC));
        children[i] = fork();
        assert(children[i] >= 0);
        if (!children[i]) {
            cpu_set_t mask;
            CPU_ZERO(&mask);
            CPU_SET(cores[i], &mask);
            assert(!sched_setaffinity(0, sizeof(mask), &mask));
            bool signal = true;
            transfer(from_child[i][1], &signal, sizeof(signal), true);
            for (unsigned rep = 0; rep < reps + 2; rep++) {
                transfer(to_child[i][0], &signal, sizeof(signal), false);
                uint64_t b = raw_time();
                int r = scan && i == 0 ? gb_cache_evict(dir, UINT64_MAX, nullptr, nullptr, nullptr)
                                       : gb_cache_publish(dir, &ids[i], fds[i]);
                if (!r && pipeline)
                    r = gb_cache_evict(dir, GB_CACHE_DEFAULT_MAX_BYTES, &ids[i], nullptr, nullptr);
                uint64_t e = raw_time() - b;
                assert(!r);
                transfer(from_child[i][1], &e, sizeof(e), true);
            }
            _exit(0);
        }
    }
    for (unsigned i = 0; i < WORKERS; i++) {
        bool signal;
        transfer(from_child[i][0], &signal, sizeof(signal), false);
    }
    for (unsigned rep = 0; rep < reps + 2; rep++) {
        if (cold || scan)
            for (unsigned i = scan ? 1 : 0; i < WORKERS; i++)
                remove_if_exists(dir, names[i]);
        bool go = true;
        uint64_t b = raw_time();
        for (unsigned i = 0; i < WORKERS; i++)
            transfer(to_child[i][1], &go, sizeof(go), true);
        uint64_t pubs = 0;
        for (unsigned i = 0; i < WORKERS; i++) {
            uint64_t e;
            transfer(from_child[i][0], &e, sizeof(e), false);
            if ((!scan || i) && e > pubs)
                pubs = e;
        }
        uint64_t e = raw_time() - b;
        if (rep >= 2)
            printf("%" PRIu64 ",%" PRIu64 ",%u\n", e, pubs, scan ? 3 : 4);
    }
    for (unsigned i = 0; i < WORKERS; i++) {
        int status;
        assert(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) &&
               !WEXITSTATUS(status));
        assert(!close(fds[i]));
        if (!same || i == 0)
            remove_if_exists(dir, names[i]);
        for (unsigned j = 0; j < 2; j++) {
            assert(!close(to_child[i][j]) && !close(from_child[i][j]));
        }
    }
    if (scan)
        remove_rows(dir, n);
    if (pipeline)
        remove_rows(dir, 31);
}
int main(int argc, char **argv)
{
    assert(argc == 7);
    int dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    const char *mode = argv[2];
    unsigned items = strtoul(argv[3], nullptr, 10), victims = strtoul(argv[4], nullptr, 10),
             reps = strtoul(argv[5], nullptr, 10);
    assert(items && reps && victims <= items);
    if (!strcmp(mode, "scan"))
        bench_scan(dir, items, victims, reps);
    else if (!strncmp(mode, "parallel-", 9))
        bench_multi(dir, mode, items, reps, argv[6]);
    else
        bench_one(dir, mode, items, reps);
    assert(!close(dir));
}
