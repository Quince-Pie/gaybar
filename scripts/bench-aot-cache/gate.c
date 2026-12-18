#define _GNU_SOURCE
#define FUSE_USE_VERSION 31
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Own only a private temporary backing directory. A real kernel lookup for
 * /gaybar/aot waits on the test owner's FIFO regardless of the request API. */
static int backing, control;
static const char *target;
static bool gate_reads;
static const char *relative(const char *path)
{
    return path[1] ? path + 1 : ".";
}
static int status(int result)
{
    return result == -1 ? -errno : result;
}
static void *initialize(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->entry_timeout = cfg->attr_timeout = cfg->negative_timeout = 0;
    cfg->use_ino = 1;
    return NULL;
}
static void barrier(const char *path)
{
    if (strcmp(path, target) || faccessat(control, "armed", F_OK, 0))
        return;
    int fd = openat(control, "blocker", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    struct fuse_context *ctx = fuse_get_context();
    dprintf(fd, "%d %s\n", ctx->pid, path);
    close(fd);
    fd = openat(control, "release", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char release;
        while (read(fd, &release, 1) < 0 && errno == EINTR) {
        }
        close(fd);
    }
}
static int metadata(const char *p, struct stat *st, struct fuse_file_info *f)
{
    if (!gate_reads)
        barrier(p);
    int result = f ? fstat((int)f->fh, st) : fstatat(backing, relative(p), st, AT_SYMLINK_NOFOLLOW);
    if (result < 0)
        return -errno;
    if (!strcmp(p, target) && !faccessat(control, "foreign-owner", F_OK, 0))
        st->st_uid = geteuid() + 1;
    return 0;
}
static int directory_create(const char *p, mode_t mode)
{
    return status(mkdirat(backing, relative(p), mode));
}
static int directory_remove(const char *p)
{
    return status(unlinkat(backing, relative(p), AT_REMOVEDIR));
}
static int remove_file(const char *p)
{
    return status(unlinkat(backing, relative(p), 0));
}
static int move(const char *a, const char *b, unsigned flags)
{
    return status(renameat2(backing, relative(a), backing, relative(b), flags));
}
static int link_file(const char *a, const char *b)
{
    return status(linkat(backing, relative(a), backing, relative(b), 0));
}
static int read_link(const char *p, char *dest, size_t n)
{
    ssize_t got = readlinkat(backing, relative(p), dest, n - 1);
    if (got < 0)
        return -errno;
    dest[got] = 0;
    return 0;
}
static int open_mode(const char *p, mode_t mode, struct fuse_file_info *f, int extra)
{
    int fd = openat(backing, relative(p), f->flags | O_CLOEXEC | extra, mode);
    if (fd < 0)
        return -errno;
    f->fh = (uint64_t)fd;
    return 0;
}
static int open_file(const char *p, struct fuse_file_info *f)
{
    if (gate_reads && !strcmp(p, target))
        f->direct_io = 1;
    return open_mode(p, 0, f, 0);
}
static int create_file(const char *p, mode_t mode, struct fuse_file_info *f)
{
    return open_mode(p, mode, f, O_CREAT);
}
static int release_file(const char *p, struct fuse_file_info *f)
{
    (void)p;
    return status(close((int)f->fh));
}
static int read_file(const char *p, char *dst, size_t n, off_t offset, struct fuse_file_info *f)
{
    if (gate_reads && !strcmp(p, target)) {
        barrier(p);
        if (!faccessat(control, "read-error", F_OK, 0))
            return -EIO;
    }
    return status((int)pread((int)f->fh, dst, n, offset));
}
static int write_file(const char *p, const char *src, size_t n, off_t offset,
                      struct fuse_file_info *f)
{
    (void)p;
    return status((int)pwrite((int)f->fh, src, n, offset));
}
static int sync_file(const char *p, int data, struct fuse_file_info *f)
{
    (void)p;
    return status(data ? fdatasync((int)f->fh) : fsync((int)f->fh));
}
static int file_mode(const char *p, mode_t mode, struct fuse_file_info *f)
{
    return status(f ? fchmod((int)f->fh, mode) : fchmodat(backing, relative(p), mode, 0));
}
static int file_lock(const char *p, struct fuse_file_info *f, int operation)
{
    (void)p;
    return status(flock((int)f->fh, operation));
}
static int file_times(const char *p, const struct timespec ts[2], struct fuse_file_info *f)
{
    return status(f ? futimens((int)f->fh, ts)
                    : utimensat(backing, relative(p), ts, AT_SYMLINK_NOFOLLOW));
}
static int truncate_file(const char *p, off_t n, struct fuse_file_info *f)
{
    if (f)
        return status(ftruncate((int)f->fh, n));
    int fd = openat(backing, relative(p), O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    int result = status(ftruncate(fd, n));
    close(fd);
    return result;
}
static int list(const char *p, void *dst, fuse_fill_dir_t fill, off_t offset,
                struct fuse_file_info *f, enum fuse_readdir_flags flags)
{
    (void)f;
    (void)flags;
    int fd = openat(backing, relative(p), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        int err = errno;
        close(fd);
        return -err;
    }
    if (offset)
        seekdir(dir, offset);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        struct stat st = {.st_ino = entry->d_ino, .st_mode = (mode_t)entry->d_type << 12};
        if (fill(dst, entry->d_name, &st, telldir(dir), 0))
            break;
    }
    closedir(dir);
    return 0;
}
int main(int argc, char **argv)
{
    if (argc != 5 && (argc != 6 || strcmp(argv[5], "read")))
        return 2;
    gate_reads = argc == 6;
    const struct fuse_operations operations = {.init = initialize,
                                               .getattr = metadata,
                                               .readlink = read_link,
                                               .mkdir = directory_create,
                                               .rmdir = directory_remove,
                                               .unlink = remove_file,
                                               .rename = move,
                                               .link = link_file,
                                               .open = open_file,
                                               .create = create_file,
                                               .release = release_file,
                                               .read = read_file,
                                               .write = write_file,
                                               .fsync = sync_file,
                                               .chmod = file_mode,
                                               .flock = file_lock,
                                               .utimens = file_times,
                                               .truncate = truncate_file,
                                               .readdir = list};
    backing = open(argv[2], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    control = open(argv[3], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (backing < 0 || control < 0)
        return 1;
    target = argv[4];
    /* The command runs with -f so the parent can supervise lifetime. */
    char *fargs[] = {argv[0], "-f", "-o", "default_permissions", argv[1]};
    int r = fuse_main(5, fargs, &operations, NULL);
    close(backing);
    close(control);
    return r;
}
