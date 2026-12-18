#include "publication.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

/* Replacement by rename needs one private name on the target filesystem.
 * Filesystems without unnamed temporary inodes use the same exclusive name
 * for preparation. Its length is independent of the destination basename. */
static int name_private(struct gb_pending_file *file)
{
    for (;;) {
        uint64_t random;
        ssize_t count = getrandom(&random, sizeof(random), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count != sizeof(random))
            return count < 0 ? -errno : -EIO;
        char name[sizeof(file->name)];
        snprintf(name, sizeof(name), ".gaybar-%016" PRIx64, random);
        if (file->fd < 0) {
            file->fd = openat(file->directory, name,
                              O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (file->fd < 0) {
                if (errno == EEXIST)
                    continue;
                return -errno;
            }
        } else if (linkat(file->fd, "", file->directory, name, AT_EMPTY_PATH) < 0) {
            if (errno == EEXIST)
                continue;
            return -errno;
        }
        strcpy(file->name, name);
        return 0;
    }
}

int gb_pending_open(struct gb_pending_file *file, int directory)
{
    *file = (struct gb_pending_file){
        .directory = directory, .fd = openat(directory, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600)};
    if (file->fd >= 0)
        return 0;
    return errno == EOPNOTSUPP || errno == EINVAL ? name_private(file) : -errno;
}

int gb_pending_write(struct gb_pending_file *file, const void *data, size_t length)
{
    const unsigned char *bytes = data;
    while (length) {
        ssize_t n = write(file->fd, bytes, length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n ? -errno : -EIO;
        bytes += n;
        length -= (size_t)n;
    }
    return 0;
}

int gb_pending_sync(const struct gb_pending_file *file)
{
    int result;
    do
        result = fdatasync(file->fd);
    while (result < 0 && errno == EINTR);
    return result < 0 ? -errno : 0;
}

int gb_pending_publish(struct gb_pending_file *file, const char *name, bool replace)
{
    if (!file->name[0]) {
        if (!replace)
            return linkat(file->fd, "", file->directory, name, AT_EMPTY_PATH) < 0 ? -errno : 0;
        int r = name_private(file);
        if (r)
            return r;
    }
    if (renameat2(file->directory, file->name, file->directory, name,
                  replace ? 0 : RENAME_NOREPLACE) < 0)
        return -errno;
    file->name[0] = 0;
    return 0;
}

void gb_pending_discard(struct gb_pending_file *file)
{
    if (file->name[0])
        unlinkat(file->directory, file->name, 0);
    if (file->fd >= 0)
        close(file->fd);
    *file = (struct gb_pending_file){.fd = -1};
}

int gb_directory_sync(int directory)
{
    int r;
    do
        r = fsync(directory);
    while (r < 0 && errno == EINTR);
    return r < 0 && errno != EINVAL && errno != EROFS ? -errno : 0;
}

enum { PAGE_BYTES = 4096, COPY_BYTES = 256 * 1024 };
static const unsigned char zero_page[PAGE_BYTES];

static int transfer(int fd, unsigned char *buffer, off_t at, size_t size, bool reading)
{
    while (size) {
        ssize_t n = reading ? pread(fd, buffer, size, at) : pwrite(fd, buffer, size, at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n ? -errno : -EIO;
        buffer += n;
        at += n;
        size -= (size_t)n;
    }
    return 0;
}

struct extent {
    off_t start, end;
};

#ifdef GB_SEED_EXTENTS
#include GB_SEED_EXTENTS

/* The map and raw image are outputs of the same immutable package build.
 * Authorize the map against the opened inode. A relocated or replaced disk
 * takes the ordinary source path even if its size and timestamps coincide. */
static bool packaged_seed(const struct stat *st)
{
    struct stat installed;
    return st->st_size == packaged_size && stat(GB_PACKAGED_SEED, &installed) == 0 &&
           installed.st_dev == st->st_dev && installed.st_ino == st->st_ino;
}

static int copy_packaged(int source, int destination, bool *source_error)
{
    if (ftruncate(destination, packaged_size) < 0)
        return -errno;
    bool kernel_copy = true;
    unsigned char *buffer = nullptr;
    int r = 0;
    for (const struct extent *e = packaged_data; e->start < e->end; ++e) {
        off_t at = e->start, dst = at;
        while (at < e->end) {
            size_t n = (uint64_t)(e->end - at) > SIZE_MAX ? SIZE_MAX : (size_t)(e->end - at);
            if (kernel_copy) {
                ssize_t copied = copy_file_range(source, &at, destination, &dst, n, 0);
                if (copied > 0 || (copied < 0 && errno == EINTR))
                    continue;
                /* Different superblocks and some filesystems require ordinary
                 * I/O. Resume after the last completed byte and retain its origin. */
                kernel_copy = false;
            }
            if (n > COPY_BYTES)
                n = COPY_BYTES;
            if (!buffer && !(buffer = malloc(COPY_BYTES))) {
                r = -ENOMEM;
                goto done;
            }
            if ((r = transfer(source, buffer, at, n, true))) {
                *source_error = true;
                goto done;
            }
            if ((r = transfer(destination, buffer, at, n, false)))
                goto done;
            at += (off_t)n;
        }
    }
done:
    free(buffer);
    return r;
}
#endif

/* A data block has one owner even if a filesystem describes several
 * unaligned data ranges inside it. Unsupported extent queries use bytes. */
static int next_extent(int fd, off_t at, off_t size, struct extent *out)
{
    if (at == size)
        return 0;
    off_t start = lseek(fd, at, SEEK_DATA), end = size;
    if (start < 0) {
        if (errno == ENXIO)
            return 0;
        if (errno != EOPNOTSUPP && errno != EINVAL)
            return -errno;
        start = at;
    } else {
        if (start < at || start >= size)
            return -ESTALE;
        end = lseek(fd, start, SEEK_HOLE);
        if (end < 0) {
            if (errno != EOPNOTSUPP && errno != EINVAL)
                return -errno;
            end = size;
        }
        if (end > size)
            end = size;
        if (start >= end)
            return -ESTALE;
    }
    start -= start % PAGE_BYTES;
    off_t pad = (off_t)(-(uint64_t)end & (PAGE_BYTES - 1));
    end += pad < size - end ? pad : size - end;
    *out = (struct extent){start, end};
    return 1;
}

static int punch(int fd, off_t from, off_t until)
{
    /* The exclusive end can reach past EOF in the last physical block. */
    if (until <= INT64_MAX - (PAGE_BYTES - 1))
        until += (off_t)(-(uint64_t)until & (PAGE_BYTES - 1));
    int r;
    do
        r = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, from, until - from);
    while (r < 0 && errno == EINTR);
    return r < 0 ? -errno : 0;
}

/* Stream nonzero runs into an empty inode. For a private CoW clone data is
 * already in place. Release allocated zero runs there, including runs that
 * span multiple reads, while preserving shared nonzero extents. */
static int sparsify(int source, int destination, off_t size, bool *source_error)
{
    bool cloned = source == destination;
    unsigned char *buffer = nullptr;
    struct extent data;
    int r;
    for (off_t at = 0;; at = data.end) {
        r = next_extent(source, at, size, &data);
        if (r <= 0) {
            if (r)
                *source_error = !cloned;
            break;
        }
        if (!buffer) {
            buffer = malloc(size < COPY_BYTES ? (size_t)size : COPY_BYTES);
            if (!buffer) {
                r = -ENOMEM;
                break;
            }
        }
        off_t zeros = -1;
        for (off_t pos = data.start; pos < data.end;) {
            size_t n = data.end - pos < COPY_BYTES ? (size_t)(data.end - pos) : COPY_BYTES;
            r = transfer(source, buffer, pos, n, true);
            if (r) {
                *source_error = !cloned;
                goto done;
            }
            size_t run = 0;
            for (size_t i = 0; i < n;) {
                size_t block = n - i < PAGE_BYTES ? n - i : PAGE_BYTES;
                if (!memcmp(buffer + i, zero_page, block)) {
                    if (cloned) {
                        if (zeros < 0)
                            zeros = pos + (off_t)i;
                    } else {
                        if (i != run && (r = transfer(destination, buffer + run, pos + (off_t)run,
                                                      i - run, false)))
                            goto done;
                        run = i + block;
                    }
                } else if (zeros >= 0) {
                    r = punch(destination, zeros, pos + (off_t)i);
                    if (r)
                        goto done;
                    zeros = -1;
                }
                i += block;
            }
            if (!cloned && run < n &&
                (r = transfer(destination, buffer + run, pos + (off_t)run, n - run, false)))
                goto done;
            pos += (off_t)n;
        }
        if (zeros >= 0 && (r = punch(destination, zeros, data.end)))
            break;
    }
done:
    free(buffer);
    return r;
}

/* Compare the union of the two sets of data extents. A punched source must
 * still be compared wherever our staged image contains data. Even a terabyte
 * of common holes requires no read, scan or allocation. */
static int compare_sparse(int source, int destination, off_t size, bool *source_error)
{
    int fds[] = {source, destination};
    struct extent spans[2] = {};
    size_t chunk = size < COPY_BYTES ? (size_t)size : COPY_BYTES;
    unsigned char *buf = nullptr;
    int r = 0;
    for (off_t at = 0; at < size;) {
        off_t start = size, end = at;
        for (size_t i = 0; i < 2; ++i) {
            if (spans[i].end <= at) {
                r = next_extent(fds[i], at, size, &spans[i]);
                if (r < 0) {
                    *source_error = i == 0;
                    goto done;
                }
                if (!r)
                    spans[i] = (struct extent){size, size};
            }
            if (spans[i].start < start)
                start = spans[i].start;
        }
        if (start == size)
            break;
        if (at < start)
            at = start;
        for (size_t i = 0; i < 2; ++i)
            if (spans[i].start <= at && end < spans[i].end)
                end = spans[i].end;
        if (!buf && !(buf = malloc(2 * chunk))) {
            r = -ENOMEM;
            break;
        }
        while (at < end) {
            size_t n = end - at < (off_t)chunk ? (size_t)(end - at) : chunk;
            if ((r = transfer(source, buf, at, n, true))) {
                *source_error = true;
                goto done;
            }
            if ((r = transfer(destination, buf + chunk, at, n, true)))
                goto done;
            if (memcmp(buf, buf + chunk, n)) {
                *source_error = true;
                r = -ESTALE;
                goto done;
            }
            at += (off_t)n;
        }
    }
    if (r > 0)
        r = 0;
done:
    free(buf);
    return r;
}

int gb_pending_copy_seed(struct gb_pending_file *file, int source, off_t size, bool *source_error)
{
    *source_error = true;
    struct stat before;
    if (fstat(source, &before) < 0)
        return -errno;
    if (!S_ISREG(before.st_mode) || size <= 0 || size % 512)
        return -EINVAL;
    if (before.st_size != size)
        return -ESTALE;
    *source_error = false;
#ifdef GB_SEED_EXTENTS
    if (packaged_seed(&before))
        return copy_packaged(source, file->fd, source_error);
#endif
    if (ioctl(file->fd, FICLONE, source) == 0) {
        struct stat clone;
        if (fstat(file->fd, &clone) < 0)
            return -errno;
        if (clone.st_size != size) {
            *source_error = true;
            return -ESTALE;
        }
        int r = sparsify(file->fd, file->fd, size, source_error);
        if (r != -EOPNOTSUPP && r != -EINVAL && r != -ENOSYS)
            return r;
        struct gb_pending_file captured = *file;
        r = gb_pending_open(file, captured.directory);
        if (!r)
            r = ftruncate(file->fd, size) < 0 ? -errno
                                              : sparsify(captured.fd, file->fd, size, source_error);
        *source_error = false; /* Both inodes belong to our destination. */
        gb_pending_discard(&captured);
        return r;
    }
    /* A failed remap may have populated part of the fresh staging inode. */
    if (ftruncate(file->fd, 0) < 0 || ftruncate(file->fd, size) < 0)
        return -errno;

    /* Both callers own this fresh read-only open description. SIGURG has
     * ignored disposition in the CLI and preparer. A competing opener requests
     * a lease break; F_GETLEASE observes the pending or expired lease. */
    bool leased = fcntl(source, F_SETSIG, SIGURG) == 0 && fcntl(source, F_SETLEASE, F_RDLCK) == 0;
    int r = sparsify(source, file->fd, size, source_error);
    if (leased) {
        if (!r && fcntl(source, F_GETLEASE) != F_RDLCK) {
            *source_error = true;
            r = -ESTALE;
        }
        (void)fcntl(source, F_SETLEASE, F_UNLCK);
    } else if (!r)
        r = compare_sparse(source, file->fd, size, source_error);
    if (r)
        return r;
    *source_error = true;
    struct stat after;
    if (fstat(source, &after) < 0)
        return -errno;
    if (before.st_size != after.st_size || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
        return -ESTALE;
    *source_error = false;
    return 0;
}
