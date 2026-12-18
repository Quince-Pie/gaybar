#include "seed.h"
#include "system/publication.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int sys_openat2(int dirfd, const char *path, const struct open_how *how)
{
    for (;;) {
        long fd = syscall(SYS_openat2, dirfd, path, how, sizeof(*how));
        if (fd >= 0)
            return (int)fd;
        if (errno != EINTR)
            return -errno;
    }
}
static int open_seed_parent(int base, const char *dst_path, int *out_dir,
                            char out_leaf[NAME_MAX + 1])
{
    if (!dst_path || !dst_path[0])
        return -EINVAL;
    int cur_fd = -1;
    const char *p = dst_path;
    if (*p == '/') {
        while (*p == '/')
            ++p;
        if (!*p)
            return -EISDIR;
        cur_fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cur_fd < 0)
            return -errno;
    } else {
        /* Configuration roots may be O_PATH. Publishing a new leaf or
         * directory edge requires fsync on the same directory inode. */
        cur_fd = openat(base, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cur_fd < 0)
            return -errno;
    }
    struct open_how dir_how = {
        .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS,
    };
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash)
            break;
        size_t len = (size_t)(slash - p);
        const char *next_p = slash + 1;
        while (*next_p == '/')
            ++next_p;
        if (!*next_p) {
            (void)close(cur_fd);
            return -EISDIR;
        }
        if (len == 0 || (len == 1 && p[0] == '.')) {
            p = next_p;
            continue;
        }
        if ((len == 2 && p[0] == '.' && p[1] == '.') || len > NAME_MAX) {
            (void)close(cur_fd);
            return len > NAME_MAX ? -ENAMETOOLONG : -EXDEV;
        }
        char comp[NAME_MAX + 1];
        memcpy(comp, p, len);
        comp[len] = '\0';
        int next_fd = sys_openat2(cur_fd, comp, &dir_how);
        if (next_fd == -ENOENT) {
            if (mkdirat(cur_fd, comp, 0700) < 0 && errno != EEXIST) {
                int e = -errno;
                (void)close(cur_fd);
                return e;
            }
            int r = gb_directory_sync(cur_fd);
            if (r < 0) {
                close(cur_fd);
                return r;
            }
            next_fd = sys_openat2(cur_fd, comp, &dir_how);
        }
        if (next_fd == -ENOTDIR) {
            struct stat st;
            if (fstatat(cur_fd, comp, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
                next_fd = -ELOOP;
        }
        if (next_fd < 0) {
            (void)close(cur_fd);
            return next_fd;
        }
        (void)close(cur_fd);
        cur_fd = next_fd;
        p = next_p;
    }
    size_t leaf_len = strlen(p);
    if (!leaf_len || (leaf_len == 1 && p[0] == '.') ||
        (leaf_len == 2 && p[0] == '.' && p[1] == '.') || leaf_len > NAME_MAX) {
        (void)close(cur_fd);
        return leaf_len > NAME_MAX ? -ENAMETOOLONG
                                   : (p[0] == '.' && p[1] == '.' ? -EXDEV : -EINVAL);
    }
    memcpy(out_leaf, p, leaf_len + 1);
    struct stat lst;
    if (fstatat(cur_fd, out_leaf, &lst, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(lst.st_mode)) {
            (void)close(cur_fd);
            return -ELOOP;
        }
        if (!S_ISREG(lst.st_mode)) {
            (void)close(cur_fd);
            return -EPERM;
        }
        *out_dir = cur_fd;
        return 1;
    }
    if (errno != ENOENT) {
        int error = -errno;
        close(cur_fd);
        return error;
    }
    *out_dir = cur_fd;
    return 0;
}

int gb_seed_materialize(int source_root, const char *source_path, int target_root,
                        const char *target_path, bool *source_error)
{
    *source_error = true;
    struct open_how how = {
        .flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY,
        .resolve = RESOLVE_NO_MAGICLINKS |
                   (source_path[0] == '/' ? 0 : RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS),
    };
    int source = sys_openat2(source_root, source_path, &how);
    if (source < 0)
        return source;
    struct stat st;
    int r = fstat(source, &st) < 0 ? -errno : 0;
    if (!r && !S_ISREG(st.st_mode))
        r = -EPERM;
    if (!r && (st.st_size <= 0 || st.st_size % 512))
        r = -EINVAL;
    if (r) {
        close(source);
        return r;
    }
    *source_error = false;
    int directory = -1;
    char leaf[NAME_MAX + 1];
    r = open_seed_parent(target_root, target_path, &directory, leaf);
    if (r > 0)
        r = 0;
    else if (!r) {
        struct gb_pending_file file;
        r = gb_pending_open(&file, directory);
        if (!r)
            r = gb_pending_copy_seed(&file, source, st.st_size, source_error);
        if (!r)
            r = gb_pending_sync(&file);
        if (!r) {
            r = gb_pending_publish(&file, leaf, false);
            if (!r)
                r = gb_directory_sync(directory);
            else if (r == -EEXIST) {
                struct stat winner;
                r = fstatat(directory, leaf, &winner, AT_SYMLINK_NOFOLLOW) < 0 ? -errno
                    : S_ISLNK(winner.st_mode)                                  ? -ELOOP
                    : S_ISREG(winner.st_mode)                                  ? 0
                                                                               : -EPERM;
            }
        }
        gb_pending_discard(&file);
    }
    if (directory >= 0)
        close(directory);
    close(source);
    return r;
}
