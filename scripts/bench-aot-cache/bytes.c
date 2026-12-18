#include "fixture.h"
static bool synth;
int __real_fstatat(int, const char *, struct stat *, int);
int __real_fstat(int, struct stat *);
static void fake(struct stat *s)
{
    if (synth && S_ISREG(s->st_mode))
        s->st_size = INT64_MAX;
}
int __wrap_fstatat(int d, const char *n, struct stat *s, int f)
{
    int r = __real_fstatat(d, n, s, f);
    if (!r)
        fake(s);
    return r;
}
int __wrap_fstat(int fd, struct stat *s)
{
    int r = __real_fstat(fd, s);
    if (!r)
        fake(s);
    return r;
}
int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    bool broken = argc == 3;
    int d = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(d >= 0);
    for (unsigned i = 0; i < 3; i++) {
        uint8_t id[32] = {};
        id[0] = i;
        char n[69];
        gb_artifact_name(id, n);
        int f = openat(d, n, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0400);
        assert(f >= 0 && !close(f));
    }
    uint64_t n, b;
    synth = true;
    assert(!gb_cache_evict(d, UINT64_MAX, nullptr, &n, &b));
    assert(n == (broken ? 0 : 1) && b == (broken ? 0 : INT64_MAX));
    printf("three independently represented off_t sizes, UINT64_MAX quota: removed %lu, expected "
           "one\n",
           (unsigned long)n);
    assert(!gb_cache_evict(d, 0, nullptr, &n, &b));
    /* The wide sum can retain exact arithmetic while the unsigned byte API saturates. */
    if (!broken)
        assert(n == 2 && b == UINT64_MAX - 1);
    synth = false;
    assert(!close(d));
}
