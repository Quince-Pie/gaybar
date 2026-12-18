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
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>
static void key(char out[GB_WALL_CACHE_NAME], unsigned id)
{
    struct gb_content_id source = {};
    memcpy(source.bytes, &id, sizeof(id));
    gb_wall_cache_key(out, &source, 100, 50, 0, 1);
}
static void put(struct gb_wall_cache *c, unsigned ix, size_t bytes, char tag)
{
    char name[GB_WALL_CACHE_NAME];
    key(name, ix);
    bool disk;
    int f = gb_wall_cache_allocate(c, bytes, &disk);
    assert(f >= 0 && disk);
    assert(pwrite(f, &tag, 1, 0) == 1);
    gb_wall_cache_publish(c, f, name, bytes);
    close(f);
}
static bool directory_traversed(int monitor)
{
    bool seen = false;
    for (;;) {
        alignas(struct inotify_event) unsigned char records[4096];
        ssize_t length = read(monitor, records, sizeof records);
        if (length < 0) {
            if (errno == EINTR)
                continue;
            assert(errno == EAGAIN);
            return seen;
        }
        assert(length > 0);
        for (size_t i = 0; i < (size_t)length;) {
            const struct inotify_event *event = (const void *)(records + i);
            assert(!(event->mask & IN_Q_OVERFLOW));
            if ((event->mask & IN_ISDIR) && (event->mask & (IN_OPEN | IN_ACCESS)))
                seen = true;
            i += sizeof(*event) + event->len;
        }
    }
}

static void check_duplicate_accounting(void)
{
    assert(!mkdir("duplicate", 0700));
    struct gb_wall_cache c = {.directory = open("duplicate", O_RDONLY | O_DIRECTORY),
                              .publish = PTHREAD_MUTEX_INITIALIZER,
                              .low = 8192,
                              .high = 12288};
    int monitor = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    assert(c.directory >= 0 && monitor >= 0);
    assert(inotify_add_watch(monitor, "duplicate", IN_OPEN | IN_ACCESS) >= 0);

    put(&c, 1, 4096, 'A');
    assert(directory_traversed(monitor) && c.bytes == 4096);
    put(&c, 1, 4096, 'B');
    assert(!directory_traversed(monitor) && c.bytes == 4096);
    put(&c, 2, 4096, 'C');
    assert(directory_traversed(monitor) && c.bytes == 8192);
    put(&c, 3, 8192, 'D');
    assert(directory_traversed(monitor) && c.bytes == 8192);

    char name[GB_WALL_CACHE_NAME];
    struct stat st;
    for (unsigned id = 1; id <= 2; ++id) {
        key(name, id);
        assert(fstatat(c.directory, name, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    }
    key(name, 3);
    assert(!fstatat(c.directory, name, &st, AT_SYMLINK_NOFOLLOW) && st.st_size == 8192);
    close(monitor);
    gb_wall_cache_finish(&c);
    close(c.directory);
}

static void check_generation_accounting(void)
{
    assert(!mkdir("versions", 0700));
    struct gb_wall_cache c = {.directory = open("versions", O_RDONLY | O_DIRECTORY),
                              .low = 8192,
                              .high = 16384,
                              .publish = PTHREAD_MUTEX_INITIALIZER};
    assert(c.directory >= 0);
    const char *names[] = {"v9-prior.rgba", "v10-prior.rgba", "v123-prior.rgba", "v-external.rgba"};
    for (size_t i = 0; i < 4; ++i) {
        int fd = openat(c.directory, names[i], O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && !ftruncate(fd, 4096));
        struct timespec old[2] = {{.tv_sec = 2}, {.tv_sec = 2}};
        assert(!futimens(fd, old));
        close(fd);
    }
    put(&c, 100, 4096, 'C');
    put(&c, 101, 4096, 'D');
    struct stat st;
    for (size_t i = 0; i < 3; ++i)
        assert(fstatat(c.directory, names[i], &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    assert(!fstatat(c.directory, names[3], &st, AT_SYMLINK_NOFOLLOW) && st.st_size == 4096);
    gb_wall_cache_finish(&c);
    close(c.directory);
}
int main(int argc, char **argv)
{
    assert(argc == 2 && !chdir(argv[1]));
    check_generation_accounting();
    check_duplicate_accounting();
    assert(!mkdir("source", 0700));
    struct gb_wall_cache c = {.directory = open("source", O_RDONLY | O_DIRECTORY),
                              .publish = PTHREAD_MUTEX_INITIALIZER,
                              .low = 8192,
                              .high = 16384};
    assert(c.directory >= 0);
    char name[GB_WALL_CACHE_NAME];
    key(name, 1);
    put(&c, 1, 4096, 'A');
    put(&c, 1, 4096, 'B');
    int hit = gb_wall_cache_read(&c, name, 4096);
    char b;
    assert(hit >= 0 && read(hit, &b, 1) == 1 && b == 'A');
    close(hit);
    assert(!rename("source", "moved") && !mkdir("source", 0700));
    int old = gb_wall_cache_read(&c, name, 4096);
    assert(old >= 0);
    close(old);
    int corrupt = openat(c.directory, name, O_WRONLY);
    assert(corrupt >= 0 && !ftruncate(corrupt, 17));
    close(corrupt);
    assert(gb_wall_cache_read(&c, name, 4096) < 0);
    put(&c, 1, 4096, 'C');
    hit = gb_wall_cache_read(&c, name, 4096);
    assert(hit >= 0 && read(hit, &b, 1) == 1 && b == 'C');
    close(hit);
    char sy[GB_WALL_CACHE_NAME];
    key(sy, 2);
    int untouched = open("target", O_RDWR | O_CREAT, 0600);
    assert(untouched >= 0 && !ftruncate(untouched, 4096));
    assert(!symlinkat("../target", c.directory, sy));
    assert(gb_wall_cache_read(&c, sy, 4096) < 0);
    put(&c, 2, 4096, 'Q');
    assert(pread(untouched, &b, 1, 0) == 1 && b == 0);
    close(untouched);
    bool disk;
    int mem = gb_wall_cache_allocate(&c, 20000, &disk);
    assert(mem >= 0 && !disk);
    close(mem);
    for (int k = 0; k < 4; k++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            struct gb_wall_cache child = {.directory = open("moved", O_DIRECTORY | O_RDONLY),
                                          .low = 8192,
                                          .high = 16384,
                                          .publish = PTHREAD_MUTEX_INITIALIZER};
            for (unsigned j = 0; j < 24; j++)
                put(&child, 10 + ((unsigned)k * 24 + j), 4096, 'Z');
            _exit(0);
        }
    }
    int status;
    for (int k = 0; k < 4; k++) {
        assert(wait(&status) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    DIR *d = opendir("moved");
    const struct dirent *e;
    size_t bytes = 0;
    while ((e = readdir(d))) {
        struct stat s;
        assert(!fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW));
        if (S_ISREG(s.st_mode))
            bytes += (size_t)s.st_size;
    }
    closedir(d);
    gb_wall_cache_finish(&c);
    close(c.directory);
    assert(bytes <= 16384);
    printf("PASS same-key winner, renamed directory-FD, repair, unrelated "
           "symlink target intact, oversize memfd, four writers under 16KiB "
           "budget (retained %zu bytes)\n",
           bytes);
}
