#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cache.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fanotify.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/magic.h>
#include <stdint.h>
#include <sys/vfs.h>
enum death { ALIVE, BEFORE_LINK, AFTER_LINK, AFTER_EVICTION };
static enum death crash;
int __real_linkat(int, const char *, int, const char *, int);
int __wrap_linkat(int f, const char *from, int d, const char *to, int flags)
{
    if (to[0] == 'v' && crash == BEFORE_LINK)
        _exit(81);
    int r = __real_linkat(f, from, d, to, flags);
    if (!r && to[0] == 'v' && crash == AFTER_LINK)
        _exit(82);
    return r;
}
int __real_unlinkat(int, const char *, int);
int __wrap_unlinkat(int d, const char *name, int flags)
{
    int r = __real_unlinkat(d, name, flags);
    if (!r && name[0] == 'v' && crash == AFTER_EVICTION)
        _exit(83);
    return r;
}
static bool no_notify, remote, alloc_fail;
static unsigned availability, flushes, after_probe;
static int group = -1, fault, mark_fault;
int __real_fstatfs(int, struct statfs *);
int __wrap_fstatfs(int fd, struct statfs *fs)
{
    int r = __real_fstatfs(fd, fs);
    if (!r && remote)
        fs->f_type = NFS_SUPER_MAGIC;
    return r;
}
void *__real_calloc(size_t, size_t);
void *__wrap_calloc(size_t n, size_t s)
{
    if (alloc_fail && after_probe) {
        alloc_fail = false;
        errno = ENOMEM;
        return NULL;
    }
    return __real_calloc(n, s);
}
int __real_fanotify_mark(int, unsigned, uint64_t, int, const char *);
int __wrap_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dir, const char *name)
{
    if (fd == group && flags == FAN_MARK_FLUSH)
        ++flushes;
    if (fd == group && name && mark_fault) {
        errno = mark_fault;
        mark_fault = 0;
        return -1;
    }
    return __real_fanotify_mark(fd, flags, mask, dir, name);
}
ssize_t __real_read(int, void *, size_t);
ssize_t __wrap_read(int fd, void *buf, size_t len)
{
    if (fd != group || !fault)
        return __real_read(fd, buf, len);
    int inject = fault;
    fault = 0;
    while (__real_read(fd, buf, len) > 0) {
    }
    assert(errno == EAGAIN);
    if (inject >= 3) {
        errno = EIO;
        return -1;
    }
    struct fanotify_event_metadata m = {.vers = FANOTIFY_METADATA_VERSION,
                                        .event_len = sizeof(m),
                                        .metadata_len = sizeof(m),
                                        .fd = FAN_NOFD,
                                        .mask = FAN_Q_OVERFLOW};
    if (inject == 2)
        m.event_len = 0;
    memcpy(buf, &m, sizeof(m));
    return sizeof(m);
}
int __real_fanotify_init(unsigned, unsigned);
int __wrap_fanotify_init(unsigned a, unsigned b)
{
    ++availability;
    if (no_notify) {
        errno = ENOSYS;
        return -1;
    }
    group = __real_fanotify_init(a, b);
    if (group >= 0)
        ++after_probe;
    return group;
}
static void setup(struct gb_wall_cache *c, int dir, const char *child)
{
    *c = (struct gb_wall_cache){.directory = openat(dir, child, O_DIRECTORY | O_RDONLY | O_CLOEXEC),
                                .high = 16384,
                                .low = 8192};
    assert(c->directory >= 0 && !pthread_mutex_init(&c->publish, NULL));
}
static void finish(struct gb_wall_cache *c)
{
    gb_wall_cache_finish(c);
    assert(!close(c->directory) && !pthread_mutex_destroy(&c->publish));
}
static void name(char key[GB_WALL_CACHE_NAME], unsigned n)
{
    snprintf(key, GB_WALL_CACHE_NAME, "v11-test-%u.rgba", n);
}
static void put(struct gb_wall_cache *c, unsigned n, size_t size)
{
    char key[GB_WALL_CACHE_NAME];
    name(key, n);
    bool disk;
    int f = gb_wall_cache_allocate(c, size, &disk);
    assert(f >= 0 && disk);
    char tag = (char)(n % 125 + 1);
    assert(pwrite(f, &tag, 1, 0) == 1);
    gb_wall_cache_publish(c, f, key, size);
    if (crash != ALIVE)
        _exit(12);
    int hit = gb_wall_cache_read(c, key, size);
    assert(hit >= 0);
    char saved;
    assert(read(hit, &saved, 1) == 1 && saved == tag);
    assert(!close(hit) && !close(f));
}
static size_t total(int dir)
{
    int copy = openat(dir, ".", O_RDONLY | O_DIRECTORY);
    DIR *d = fdopendir(copy);
    assert(d);
    size_t used = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, "v11-", 4))
            continue;
        struct stat st;
        assert(!fstatat(dir, e->d_name, &st, AT_SYMLINK_NOFOLLOW));
        if (S_ISREG(st.st_mode))
            used += (size_t)st.st_size;
    }
    closedir(d);
    return used;
}
static void external_file(int dir, unsigned n, size_t amount, bool replace)
{
    char key[GB_WALL_CACHE_NAME];
    name(key, n);
    int f;
    if (replace) {
        f = openat(dir, "replacement", O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(f >= 0 && !ftruncate(f, amount) && !close(f));
        assert(!renameat(dir, "replacement", dir, key));
    } else {
        f = openat(dir, key, O_CREAT | O_WRONLY, 0600);
        assert(f >= 0 && !ftruncate(f, amount) && !close(f));
    }
}
#include "quota_warm.h"

static void external_paths(int base, const char *location)
{
    assert(!mkdirat(base, location, 0700));
    struct gb_wall_cache a, b;
    setup(&a, base, location);
    setup(&b, base, location);
    warm(&a);
    put(&a, 1, 4096);
    put(&a, 2, 4096);
    put(&a, 3, 4096);
    char key[GB_WALL_CACHE_NAME];
    name(key, 1);
    int old = gb_wall_cache_read(&a, key, 4096);
    assert(old >= 0);
    assert(!unlinkat(a.directory, key, 0));
    put(&a, 4, 4096);
    assert(total(a.directory) == 12288);
    external_file(a.directory, 2, 8192, true); /* Same name, different inode. */
    put(&a, 5, 4096);
    assert(total(a.directory) <= 16384);
    external_file(a.directory, 5, 16384,
                  false); /* In-place growth with unchanged directory contents. */
    put(&a, 6, 4096);
    assert(total(a.directory) <= 16384);
    external_file(a.directory, 111, 16384, true); /* Newly renamed managed name. */
    put(&b, 7, 4096);
    assert(total(a.directory) <= 16384);
    put(&a, 8, 4096);
    assert(total(a.directory) <= 16384); /* Old owner returns. */
    char tag = 0;
    assert(read(old, &tag, 1) == 1 && tag == 2 && !close(old));
    finish(&a);
    finish(&b);
    int reopened = openat(base, location, O_DIRECTORY);
    assert(reopened >= 0);
    external_file(reopened, 88, 16384, false);
    assert(!close(reopened));
    setup(&a, base, location);
    put(&a, 9, 4096);
    assert(total(a.directory) <= 16384);
    finish(&a);
}
static void interrupted(int root, enum death death)
{
    char sub[32];
    snprintf(sub, sizeof(sub), "kill-%d", death);
    assert(!mkdirat(root, sub, 0700));
    struct gb_wall_cache a;
    setup(&a, root, sub);
    for (unsigned i = 0; i < (death == AFTER_EVICTION ? 4 : 2); ++i)
        put(&a, i, 4096);
    pid_t p = fork();
    assert(p >= 0);
    if (!p) {
        struct gb_wall_cache other;
        setup(&other, root, sub);
        crash = death;
        put(&other, 70, death == AFTER_EVICTION ? 8192 : 4096);
        _exit(15);
    }
    int status;
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) &&
           WEXITSTATUS(status) == 80 + (int)death);
    put(&a, 77, 8192);
    assert(total(a.directory) <= 16384);
    finish(&a);
}
static size_t mark_count(void)
{
    char path[64], line[1024];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", group);
    FILE *in = fopen(path, "re");
    if (!in)
        return 0;
    size_t n = 0;
    while (fgets(line, sizeof(line), in))
        if (!strncmp(line, "fanotify ino:", 13))
            ++n;
    fclose(in);
    return n;
}
static void extended(int root, unsigned kind)
{
    char dir[48];
    snprintf(dir, sizeof(dir), "extended-%u", kind);
    assert(!mkdirat(root, dir, 0700));
    struct gb_wall_cache a;
    setup(&a, root, dir);
    if (kind == 4)
        alloc_fail = true;
    warm(&a);
    if (kind == 4) {
        assert(!a.watch);
        alloc_fail = false;
        warm(&a);
    }
    put(&a, 1, 4096);
    put(&a, 2, 4096);
    char key[GB_WALL_CACHE_NAME];
    name(key, 1);
    assert(!linkat(a.directory, key, root, dir + 7, 0));
    int alias = openat(root, dir + 7, O_RDWR);
    assert(alias >= 0 && !ftruncate(alias, 16384));
    close(alias);
    if (kind < 3 && a.watch)
        fault = (int)kind + 1;
    if (kind == 3 && a.watch)
        mark_fault = ENOSPC;
    if (kind == 5) {
        /* A bounded drain discovers the full inventory under a large backlog. */
        for (unsigned n = 0; n < 768; ++n)
            external_file(a.directory, 900 + n, 1, true);
    }
    put(&a, 3, 4096);
    assert(total(a.directory) <= a.high);
    if (kind < 3)
        assert(!fault);
    if (kind == 3) {
        /* The first publish after the alias resize can collect the modification
         * before the creation. Another arrival definitely exercises mark failure. */
        put(&a, 4, 4096);
        assert(!mark_fault);
        if (!a.watch)
            warm(&a);
    }
    if (kind == 6 && a.watch) {
        fault = 1;
        put(&a, 99, 1);
        assert(!fault);
        size_t initial = mark_count(), max = 0;
        unsigned before = flushes;
        for (unsigned n = 0; n < 1200; ++n) {
            char k[GB_WALL_CACHE_NAME], out[64];
            name(k, 5000 + n);
            put(&a, 5000 + n, 1);
            snprintf(out, sizeof(out), "outside-%u", n);
            assert(!linkat(a.directory, k, root, out, 0));
            put(&a, 7000 + n, 1);
            assert(!unlinkat(a.directory, k, 0));
            name(k, 7000 + n);
            assert(!unlinkat(a.directory, k, 0));
            if (n % 20 == 0) {
                size_t live = mark_count();
                if (max < live)
                    max = live;
            }
        }
        assert(flushes > before && max <= 2 * (initial + 8) + 8);
        printf("outside-alias churn started with %zu marks; peak sampled %zu, renewals %u\n",
               initial, max, flushes - before);
    }
    finish(&a);
    assert(!unlinkat(root, dir + 7, 0));
}

static void sparse_overflow(int root)
{
    assert(!mkdirat(root, "enormous", 0700));
    struct gb_wall_cache c;
    setup(&c, root, "enormous");
    char n[32];
    for (unsigned j = 0; j < 3; ++j) {
        snprintf(n, sizeof(n), "v123-giant-%u.rgba", j);
        int fd = openat(c.directory, n, O_RDWR | O_CREAT | O_EXCL, 0600);
        assert(fd >= 0);
        if (ftruncate(fd, INT64_MAX - ((off_t)1 << 24))) {
            assert(errno == EFBIG || errno == EINVAL || errno == ENOSPC);
            close(fd);
            finish(&c);
            puts("filesystem limits individual sparse files below the overflow fixture");
            return;
        }
        close(fd);
    }
    put(&c, 42, 4096);
    for (unsigned j = 0; j < 3; ++j) {
        snprintf(n, sizeof(n), "v123-giant-%u.rgba", j);
        struct stat st;
        assert(fstatat(c.directory, n, &st, 0) < 0 && errno == ENOENT);
    }
    finish(&c);
    puts("aggregate sparse bytes above UINT64_MAX evicted to the low watermark");
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    int root = open(argv[1], O_DIRECTORY | O_RDONLY);
    assert(root >= 0);
    sparse_overflow(root);
    external_paths(root, "notifications");
    no_notify = true;
    external_paths(root, "unavailable");
    no_notify = false;
    unsigned count = availability;
    remote = true;
    external_paths(root, "unknown-filesystem");
    remote = false;
    assert(availability == count);
    for (unsigned i = 0; i < 8; ++i)
        extended(root, i);
    for (enum death d = BEFORE_LINK; d <= AFTER_EVICTION; ++d)
        interrupted(root, d);
    close(root);
    printf("watch groups %u, mark flushes %u\n", after_probe, flushes);
    puts("PASS independent owners, external unlink/rename/new name/in-place growth, pinned old "
         "reader, reopen, unavailable notifications, death before link, after link and during "
         "eviction");
}
