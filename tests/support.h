#ifndef GAYBAR_TEST_SUPPORT_H
#define GAYBAR_TEST_SUPPORT_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "%s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #condition, errno);      \
            abort();                                                                               \
        }                                                                                          \
    } while (false)

static inline uint64_t test_now(void)
{
    struct timespec now;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static inline uint64_t test_deadline(void)
{
    return test_now() + UINT64_C(5000000000);
}

static inline const char *gb_test_build_dir(void)
{
    const char *env = getenv("GB_TEST_BUILD_DIR");
    return (env && *env) ? env : "build/gcc-debug";
}

static inline const char *gb_test_build_path(char *buf, size_t cap, const char *rel)
{
    CHECK(buf != nullptr && cap > 0 && rel != nullptr);
    while (*rel == '/')
        ++rel;
    const char *dir = gb_test_build_dir();
    size_t dlen = strlen(dir);
    while (dlen > 1 && dir[dlen - 1] == '/')
        --dlen;
    int n = *rel ? snprintf(buf, cap, "%.*s/%s", (int)dlen, dir, rel)
                 : snprintf(buf, cap, "%.*s", (int)dlen, dir);
    CHECK(n > 0 && (size_t)n < cap);
    return buf;
}

static inline const char *gb_test_preparer(void)
{
    static thread_local char executable[PATH_MAX];
    return gb_test_build_path(executable, sizeof(executable), "libexec/gaybar-prepare");
}

static inline void gb_test_copy_fd_into(int dir_fd, const char *dst_name, const char *src_path,
                                        mode_t mode)
{
    int src = open(src_path, O_RDONLY | O_CLOEXEC);
    int dst = openat(dir_fd, dst_name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, mode);
    CHECK(src >= 0 && dst >= 0);
#ifdef FICLONE
    if (ioctl(dst, FICLONE, src) == 0) {
        CHECK(fchmod(dst, mode) == 0 && close(src) == 0 && close(dst) == 0);
        return;
    }
#endif
    uint8_t buf[65536];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0) {
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(dst, buf + off, (size_t)n - off);
            CHECK(w > 0);
            off += (size_t)w;
        }
    }
    CHECK(n == 0 && fchmod(dst, mode) == 0 && close(src) == 0 && close(dst) == 0);
}

/* Seeds a private 0700 AOT cache directory fd from $XDG_CACHE_HOME/gaybar/aot
 * (pre-warmed by Makefile), preserving 0400 mode and st_nlink == 1 required by
 * gb_cache_acquire so tests never cold-invoke wamrc unless explicitly testing it. */
static inline void gb_test_seed_cache(int dst_cache_fd)
{
    CHECK(dst_cache_fd >= 0);
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (!xdg || xdg[0] != '/')
        return;
    char aot_dir[PATH_MAX];
    size_t xlen = strlen(xdg);
    while (xlen > 1 && xdg[xlen - 1] == '/')
        --xlen;
    int n = snprintf(aot_dir, sizeof(aot_dir), "%.*s/gaybar/aot", (int)xlen, xdg);
    if (n <= 0 || (size_t)n >= sizeof(aot_dir))
        return;
    int src_dir = open(aot_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (src_dir < 0)
        return;
    DIR *dir = fdopendir(src_dir);
    if (!dir) {
        (void)close(src_dir);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        size_t len = strlen(de->d_name);
        if (len <= 4 || memcmp(de->d_name + len - 4, ".gba", 4) != 0)
            continue;
        int sfd = openat(src_dir, de->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (sfd < 0)
            continue;
        struct stat st = {};
        if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode)) {
            (void)close(sfd);
            continue;
        }
        int dfd = openat(dst_cache_fd, de->d_name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0400);
        if (dfd < 0) {
            (void)close(sfd);
            continue;
        }
        bool ok = false;
#ifdef FICLONE
        if (ioctl(dfd, FICLONE, sfd) == 0)
            ok = true;
#endif
        if (!ok) {
            uint8_t buf[65536];
            ssize_t r;
            ok = true;
            while ((r = read(sfd, buf, sizeof(buf))) > 0) {
                size_t off = 0;
                while (off < (size_t)r) {
                    ssize_t w = write(dfd, buf + off, (size_t)r - off);
                    if (w <= 0) {
                        ok = false;
                        break;
                    }
                    off += (size_t)w;
                }
                if (!ok)
                    break;
            }
            if (r < 0)
                ok = false;
        }
        if (ok)
            ok = (fchmod(dfd, 0400) == 0);
        (void)close(sfd);
        (void)close(dfd);
        if (!ok)
            (void)unlinkat(dst_cache_fd, de->d_name, 0);
    }
    (void)closedir(dir);
}

static inline int gb_test_open_seeded_cache(int parent_fd, const char *name)
{
    if (mkdirat(parent_fd, name, 0700) < 0)
        CHECK(errno == EEXIST);
    int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0 && fchmod(fd, 0700) == 0);
    gb_test_seed_cache(fd);
    return fd;
}

static inline void gb_test_wipe_dir(int dir_fd)
{
    int dup_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    CHECK(dup_fd >= 0);
    DIR *dir = fdopendir(dup_fd);
    CHECK(dir != nullptr);
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        CHECK(unlinkat(dir_fd, de->d_name, 0) == 0);
    }
    CHECK(closedir(dir) == 0);
}

#endif
