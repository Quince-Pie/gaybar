#include "paths.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int gb_bundle_path(const char *member, char **out)
{
    if (!out || !member || !*member || *member == '/')
        return -EINVAL;
    *out = nullptr;
    size_t capacity = 256;
    char *path = nullptr;
    for (;;) {
        void *grown = realloc(path, capacity);
        if (!grown) {
            free(path);
            return -ENOMEM;
        }
        path = grown;
        ssize_t length = readlink("/proc/self/exe", path, capacity - 1);
        if (length < 0) {
            int result = -errno;
            free(path);
            return result;
        }
        if ((size_t)length < capacity - 1) {
            path[length] = 0;
            break;
        }
        if (ckd_mul(&capacity, capacity, 2)) {
            free(path);
            return -EOVERFLOW;
        }
    }
    char *slash = strrchr(path, '/');
    if (!slash) {
        free(path);
        return -ENOENT;
    }
    size_t prefix = (size_t)(slash - path) + 1, suffix = strlen(member) + 1, needed;
    if (ckd_add(&needed, prefix, suffix)) {
        free(path);
        return -EOVERFLOW;
    }
    if (needed > capacity) {
        void *grown = realloc(path, needed);
        if (!grown) {
            free(path);
            return -ENOMEM;
        }
        path = grown;
    }
    memcpy(path + prefix, member, suffix);
    *out = path;
    return 0;
}

static int child_directory(int parent, const char *name, bool private_dir)
{
    int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (private_dir ? O_NOFOLLOW : 0);
    int fd = openat(parent, name, flags);
    if (fd < 0 && errno == ENOENT) {
        if (mkdirat(parent, name, 0700) < 0 && errno != EEXIST)
            return -errno;
        fd = openat(parent, name, flags);
    }
    if (fd < 0)
        return -errno;
    struct stat info;
    int result = fstat(fd, &info) < 0 ? -errno : 0;
    if (!result && private_dir && (info.st_uid != geteuid() || (info.st_mode & 077)))
        result = -EPERM;
    if (result < 0) {
        (void)close(fd);
        return result;
    }
    return fd;
}

static int directory_tree(const char *path)
{
    if (!path || *path != '/')
        return -EINVAL;
    char *copy = strdup(path);
    if (!copy)
        return -ENOMEM;
    int directory = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        int result = -errno;
        free(copy);
        return result;
    }
    char *cursor = copy + 1;
    while (*cursor) {
        while (*cursor == '/')
            ++cursor;
        if (!*cursor)
            break;
        char *end = strchr(cursor, '/');
        if (end)
            *end = 0;
        int child = child_directory(directory, cursor, false);
        (void)close(directory);
        directory = child;
        if (child < 0 || !end)
            break;
        cursor = end + 1;
    }
    free(copy);
    return directory;
}

const char *gb_user_cache_root(bool *append_dot_cache)
{
    const char *base = getenv("XDG_CACHE_HOME");
    *append_dot_cache = !base || *base != '/';
    return *append_dot_cache ? getenv("HOME") : base;
}
int gb_user_aot_cache(void)
{
    bool append_dot_cache;
    int directory = directory_tree(gb_user_cache_root(&append_dot_cache));
    if (directory >= 0 && append_dot_cache) {
        int child = child_directory(directory, ".cache", false);
        (void)close(directory);
        directory = child;
    }
    if (directory < 0)
        return directory;
    static const char *const components[] = {"gaybar", "aot"};
    for (unsigned i = 0; i < sizeof(components) / sizeof(components[0]); ++i) {
        int child = child_directory(directory, components[i], true);
        (void)close(directory);
        directory = child;
        if (directory < 0)
            break;
    }
    return directory;
}

int gb_user_runtime_dir(char **out_dir)
{
    if (!out_dir)
        return -EINVAL;
    *out_dir = nullptr;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    const char *parent_path = (xdg && *xdg == '/') ? xdg : "/tmp";
    int pfd = open(parent_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0)
        return -errno;
    char leaf[64];
    if (xdg && *xdg == '/')
        (void)snprintf(leaf, sizeof(leaf), "gaybar");
    else
        (void)snprintf(leaf, sizeof(leaf), "gaybar-%lu", (unsigned long)geteuid());
    int dfd = child_directory(pfd, leaf, true);
    (void)close(pfd);
    if (dfd < 0)
        return dfd;
    (void)close(dfd);
    size_t plen = strlen(parent_path);
    while (plen > 1 && parent_path[plen - 1] == '/')
        --plen;
    size_t llen = strlen(leaf), total;
    if (ckd_add(&total, plen, llen) || ckd_add(&total, total, 2))
        return -EOVERFLOW;
    char *dir = malloc(total);
    if (!dir)
        return -ENOMEM;
    memcpy(dir, parent_path, plen);
    dir[plen] = '/';
    memcpy(dir + plen + 1, leaf, llen + 1);
    *out_dir = dir;
    return 0;
}

static int join_config_candidate(const char *base, size_t base_len, const char *mid,
                                 char **out_path)
{
    while (base_len > 1 && base[base_len - 1] == '/')
        --base_len;
    static constexpr char tail[] = "/gaybar/config.kdl";
    size_t mlen = mid ? strlen(mid) : 0;
    size_t total;
    if (ckd_add(&total, base_len, mlen) || ckd_add(&total, total, sizeof(tail)))
        return -EOVERFLOW;
    char *buf = malloc(total);
    if (!buf)
        return -ENOMEM;
    memcpy(buf, base, base_len);
    if (mlen)
        memcpy(buf + base_len, mid, mlen);
    memcpy(buf + base_len + mlen, tail, sizeof(tail));
    *out_path = buf;
    return 0;
}

static int probe_config_file(const char *path)
{
    if (!path)
        return -ENOENT;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        int err = errno;
        if (err == ENOENT || err == ENOTDIR)
            return -ENOENT;
        return -err;
    }
    struct stat st;
    int r = fstat(fd, &st) < 0 ? -errno : 0;
    (void)close(fd);
    if (r < 0)
        return r;
    if (S_ISDIR(st.st_mode))
        return -EISDIR;
    if (!S_ISREG(st.st_mode))
        return -EINVAL;
    return 0;
}

static bool has_dotdot_segment(const char *rel)
{
    const char *p = rel;
    while (*p) {
        while (*p == '/')
            ++p;
        const char *seg = p;
        while (*p && *p != '/')
            ++p;
        size_t len = (size_t)(p - seg);
        if (len == 2 && seg[0] == '.' && seg[1] == '.')
            return true;
    }
    return false;
}

int gb_bundle_asset_path(const char *member, char **out_path)
{
    if (!out_path || !member || !*member || *member == '/' || has_dotdot_segment(member))
        return -EINVAL;
    *out_path = nullptr;

    char *cand = nullptr;
    int r = gb_bundle_path(member, &cand);
    if (r < 0)
        return r;
    int pr = probe_config_file(cand);
    if (pr == 0) {
        *out_path = cand;
        return 0;
    }
    free(cand);
    if (pr != -ENOENT)
        return pr;

    static constexpr char alt_prefix[] = "../libexec/gaybar/";
    size_t mlen = strlen(member), alt_len;
    if (ckd_add(&alt_len, sizeof(alt_prefix), mlen))
        return -EOVERFLOW;
    char *alt_rel = malloc(alt_len);
    if (!alt_rel)
        return -ENOMEM;
    memcpy(alt_rel, alt_prefix, sizeof(alt_prefix) - 1);
    memcpy(alt_rel + sizeof(alt_prefix) - 1, member, mlen + 1);

    r = gb_bundle_path(alt_rel, &cand);
    free(alt_rel);
    if (r < 0)
        return r;
    pr = probe_config_file(cand);
    if (pr == 0) {
        *out_path = cand;
        return 0;
    }
    free(cand);
    return pr;
}

int gb_xdg_config_write_path(char **out_path)
{
    if (!out_path)
        return -EINVAL;
    *out_path = nullptr;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg == '/')
        return join_config_candidate(xdg, strlen(xdg), nullptr, out_path);
    const char *home = getenv("HOME");
    if (home && *home == '/')
        return join_config_candidate(home, strlen(home), "/.config", out_path);
    return -ENOENT;
}

int gb_xdg_config_discover(char **out_path)
{
    if (!out_path)
        return -EINVAL;
    *out_path = nullptr;

    char *primary = nullptr;
    int r = gb_xdg_config_write_path(&primary);
    if (r == 0) {
        int pr = probe_config_file(primary);
        if (pr == 0) {
            *out_path = primary;
            return 0;
        }
        free(primary);
        if (pr != -ENOENT)
            return pr;
    } else if (r != -ENOENT) {
        return r;
    }

    const char *dirs = getenv("XDG_CONFIG_DIRS");
    if (!dirs || !*dirs)
        dirs = "/etc/xdg";
    const char *cursor = dirs;
    while (*cursor) {
        const char *colon = strchr(cursor, ':');
        size_t len = colon ? (size_t)(colon - cursor) : strlen(cursor);
        if (len > 0 && cursor[0] == '/') {
            char *cand = nullptr;
            r = join_config_candidate(cursor, len, nullptr, &cand);
            if (r < 0)
                return r;
            int pr = probe_config_file(cand);
            if (pr == 0) {
                *out_path = cand;
                return 0;
            }
            free(cand);
            if (pr != -ENOENT)
                return pr;
        }
        if (!colon)
            break;
        cursor = colon + 1;
    }
    return -ENOENT;
}
