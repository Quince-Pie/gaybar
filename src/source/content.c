#include "source/content.h"

#include <blake3.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <linux/magic.h>
#include <linux/memfd.h>
#include <linux/stat.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

/* Explicit offsets preserve the input cursor and advance after partial I/O. */
static int transfer(int fd, unsigned char *buffer, size_t length, off_t offset, bool writing)
{
    while (length) {
        ssize_t n =
            writing ? pwrite(fd, buffer, length, offset) : pread(fd, buffer, length, offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return writing ? -EIO : -ESTALE;
        buffer += n;
        length -= (size_t)n;
        offset += n;
    }
    return 0;
}

static int query(int fd, unsigned fields, struct statx *st)
{
    return syscall(SYS_statx, fd, "", AT_EMPTY_PATH, fields, st) < 0 ? -errno : 0;
}

static int source_info(int fd, uint64_t limit, struct statx *st)
{
    int r = query(fd, STATX_TYPE | STATX_SIZE | STATX_MTIME | STATX_CTIME, st);
    if (r < 0)
        return r;
    if (!(st->stx_mask & STATX_TYPE) || (st->stx_mode & S_IFMT) != S_IFREG)
        return -EINVAL;
    if (!(st->stx_mask & STATX_SIZE) || st->stx_size > limit)
        return -EFBIG;
    if (st->stx_size > INT64_MAX)
        return -EOVERFLOW;
    return 0;
}

static int measured(int fd, const struct statx *st, struct gb_content_id *id)
{
    /* The attribute is a cheap positive hint. The measure ioctl certifies the
     * inode, including on filesystems that omit this bit from attributes_mask. */
    if (!(st->stx_attributes & STATX_ATTR_VERITY))
        return 0;
    struct {
        uint16_t algorithm, length;
        unsigned char digest[64];
    } value = {.length = sizeof(value.digest)};
    if (ioctl(fd, FS_IOC_MEASURE_VERITY, &value) < 0)
        return errno == ENODATA || errno == ENOTTY || errno == EOPNOTSUPP ? 0 : -errno;
    if (value.length > sizeof(value.digest) || !value.length)
        return -EBADMSG;
    unsigned char domain[] = {1, (unsigned char)value.algorithm,
                              (unsigned char)(value.algorithm >> 8)};
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, domain, sizeof(domain));
    blake3_hasher_update(&hash, value.digest, value.length);
    blake3_hasher_finalize(&hash, id->bytes, sizeof(id->bytes));
    return 1;
}

enum { CHUNK = 256 * 1024 };

static bool changed_time(struct statx_timestamp a, struct statx_timestamp b)
{
    return a.tv_sec != b.tv_sec || a.tv_nsec != b.tv_nsec;
}

static int digest_bytes(int fd, uint64_t size, int destination, const struct statx *observed,
                        struct gb_content_id *id)
{
    /* Read, hash and optionally deposit each chunk while it is still hot. */
    size_t capacity = size > CHUNK ? CHUNK : (size_t)size;
    unsigned char *scratch = capacity ? malloc(capacity) : NULL;
    if (capacity && !scratch)
        return -ENOMEM;
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    const unsigned char domain = 0;
    blake3_hasher_update(&hash, &domain, 1);
    int r = 0;
    for (uint64_t offset = 0; offset < size;) {
        size_t n = size - offset > CHUNK ? CHUNK : (size_t)(size - offset);
        r = transfer(fd, scratch, n, (off_t)offset, false);
        if (r < 0)
            break;
        blake3_hasher_update(&hash, scratch, n);
        if (destination >= 0) {
            r = transfer(destination, scratch, n, (off_t)offset, true);
            if (r < 0)
                break;
        }
        offset += n;
    }
    if (!r && observed) {
        struct statx after;
        r = query(fd, STATX_SIZE | STATX_MTIME | STATX_CTIME, &after);
        if (!r && (after.stx_size != size ||
                   ((observed->stx_mask & STATX_MTIME) &&
                    changed_time(observed->stx_mtime, after.stx_mtime)) ||
                   ((observed->stx_mask & STATX_CTIME) &&
                    changed_time(observed->stx_ctime, after.stx_ctime))))
            r = -ESTALE;
    }
    if (!r)
        blake3_hasher_finalize(&hash, id->bytes, sizeof(id->bytes));
    free(scratch);
    return r;
}

void gb_content_memory(const void *encoded, size_t length, struct gb_content_id *out)
{
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    const unsigned char domain = 0;
    blake3_hasher_update(&hash, &domain, 1);
    blake3_hasher_update(&hash, encoded, length);
    out->size = length;
    blake3_hasher_finalize(&hash, out->bytes, sizeof(out->bytes));
}

int gb_content_certificate(int fd, uint64_t limit, struct gb_content_id *out)
{
    struct statx st;
    int r = source_info(fd, limit, &st);
    if (r < 0)
        return r;
    struct gb_content_id id = {.size = st.stx_size};
    r = measured(fd, &st, &id);
    if (r > 0)
        *out = id;
    return r;
}

int gb_content_identify(int fd, uint64_t limit, struct gb_content_id *out)
{
    struct statx st;
    int r = source_info(fd, limit, &st);
    if (r < 0)
        return r;
    struct gb_content_id id = {.size = st.stx_size};
    r = measured(fd, &st, &id);
    if (!r)
        r = digest_bytes(fd, id.size, -1, &st, &id);
    if (r < 0)
        return r;
    *out = id;
    return 0;
}

/* These descriptors stay unlinked, including when the directory is shared.
 * A filesystem-backed destination can evict dirty pages under memory pressure. */
static int private_file(int directory, const char *path)
{
    return openat(directory, path, O_TMPFILE | O_EXCL | O_CLOEXEC | O_RDWR, 0600);
}

static bool memory_backed(int fd)
{
    struct statfs fs;
    return fstatfs(fd, &fs) == 0 && (fs.f_type == TMPFS_MAGIC || fs.f_type == RAMFS_MAGIC);
}

/* Large uncached images can still use ordinary temporary storage. A caller's
 * RAM-backed directory remains usable if all temporary directories are in RAM. */
static int disk_temporary(size_t *next)
{
    const char *directories[] = {getenv("TMPDIR"), "/tmp", "/var/tmp"};
    while (*next < sizeof(directories) / sizeof(*directories)) {
        size_t i = (*next)++;
        const char *path = directories[i];
        if (!path || path[0] != '/' || (i && directories[0] && !strcmp(path, directories[0])))
            continue;
        int fd = private_file(AT_FDCWD, path);
        if (fd >= 0) {
            if (!memory_backed(fd))
                return fd;
            close(fd);
        }
    }
    return -1;
}

static int capture_private(int source, int target, const struct statx *st, struct gb_content_id *id)
{
    struct file_clone_range range = {.src_fd = source, .src_length = id->size};
    if (id->size && ioctl(target, FICLONERANGE, &range) == 0) {
        struct statx after;
        int r = query(source, STATX_SIZE, &after);
        if (r < 0)
            return r;
        if (after.stx_size != id->size)
            return -ESTALE;
        return digest_bytes(target, id->size, -1, NULL, id);
    }
    return digest_bytes(source, id->size, target, st, id);
}

int gb_content_snapshot(int fd, int target_dirfd, uint64_t limit, struct gb_content_id *out)
{
    struct statx st;
    int r = source_info(fd, limit, &st);
    if (r < 0)
        return r;
    struct gb_content_id id = {.size = st.stx_size};
    r = measured(fd, &st, &id);
    if (r < 0)
        return r;
    if (r > 0) {
        /* This exclusively opened, immutable source can itself supply the
         * decoder. Its duplicate shares the original's seek position. */
        if (lseek(fd, 0, SEEK_SET) < 0)
            return -errno;
        int immutable = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (immutable < 0)
            return -errno;
        *out = id;
        return immutable;
    }
    /* Crossing RLIMIT_FSIZE would send SIGXFSZ, so reject before writing. */
    struct rlimit file_limit;
    if (getrlimit(RLIMIT_FSIZE, &file_limit) < 0)
        return -errno;
    if (id.size > file_limit.rlim_cur)
        return -EFBIG;
    int disk = target_dirfd < 0 ? -1 : private_file(target_dirfd, ".");
    if (disk >= 0 && memory_backed(disk)) {
        close(disk);
        disk = -1;
    }
    /* Advance after capacity errors. Directories on a single filesystem can
     * have separate project quotas and mount-specific write permissions. */
    size_t next = 0;
    for (;;) {
        if (disk >= 0) {
            r = capture_private(fd, disk, &st, &id);
            if (!r) {
                *out = id;
                return disk;
            }
            bool storage = r == -ENOSPC || r == -EDQUOT || r == -EROFS;
            close(disk);
            if (!storage)
                return r;
        }
        if (id.size <= CHUNK || (disk = disk_temporary(&next)) < 0)
            break;
    }
    int tmp = memfd_create("gaybar-source", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (tmp < 0)
        return -errno;
    r = digest_bytes(fd, id.size, tmp, &st, &id);
    if (r < 0)
        goto bad;
    if (fcntl(tmp, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        r = -errno;
        goto bad;
    }
    *out = id;
    return tmp;
bad:
    close(tmp);
    return r;
}
