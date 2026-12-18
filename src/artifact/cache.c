#include "cache.h"
#include "worker/wire.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int gb_cache_check_directory(int directory)
{
    struct stat info;
    if (fstat(directory, &info) < 0)
        return -errno;
    if (!S_ISDIR(info.st_mode))
        return -ENOTDIR;
    if (info.st_uid != geteuid() || (info.st_mode & 077))
        return -EPERM;
    return 0;
}

static bool owned_file(const struct stat *info)
{
    /* An opened old generation may already have been unlinked by replacement. */
    return S_ISREG(info->st_mode) && info->st_uid == geteuid() && (info->st_mode & 0777) == 0400 &&
           info->st_nlink <= 1;
}

static int acquire_lock(int fd, int mode)
{
    int result;
    do {
        result = flock(fd, mode);
    } while (result < 0 && errno == EINTR);
    return result < 0 ? -errno : 0;
}
static int locked_directory(int directory, int mode)
{
    /* fork, dup and SCM_RIGHTS share an open description. This operation owns its lock. */
    int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    int result = acquire_lock(fd, mode);
    if (result < 0) {
        (void)close(fd);
        return result;
    }
    return fd;
}

static void remove_damaged(int directory, const char *name, const struct stat *damaged)
{
    int lock = locked_directory(directory, LOCK_EX);
    if (lock < 0)
        return;
    struct stat current;
    if (fstatat(directory, name, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
        current.st_dev == damaged->st_dev && current.st_ino == damaged->st_ino &&
        owned_file(&current))
        (void)unlinkat(directory, name, 0);
    (void)close(lock);
}

static int copy_bytes(int source, int destination, uint64_t length)
{
    uint8_t buffer[65536];
    uint64_t offset = 0;
    while (offset < length) {
        size_t requested =
            length - offset > sizeof(buffer) ? sizeof(buffer) : (size_t)(length - offset);
        ssize_t n = pread(source, buffer, requested, (off_t)offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return -EBADMSG;
        size_t written = 0;
        while (written < (size_t)n) {
            ssize_t amount = pwrite(destination, buffer + written, (size_t)n - written,
                                    (off_t)(offset + written));
            if (amount < 0) {
                if (errno == EINTR)
                    continue;
                return -errno;
            }
            if (!amount)
                return -EIO;
            written += (size_t)amount;
        }
        offset += (uint64_t)n;
    }
    return 0;
}

int gb_cache_restore(int directory, const struct gb_artifact_identity *identity, int destination)
{
    if (!identity)
        return -EINVAL;
    int result = gb_cache_check_directory(directory);
    if (result < 0)
        return result;
    struct stat destination_info;
    if (fstat(destination, &destination_info) < 0)
        return -errno;
    if (!S_ISREG(destination_info.st_mode) || destination_info.st_size)
        return -EINVAL;
    int seals = fcntl(destination, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    if (seals & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL))
        return -EPERM;
    char name[69];
    gb_artifact_name(identity->key, name);
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    struct stat info;
    bool is_owned = false;
    if (fstat(fd, &info) < 0) {
        result = -errno;
        goto done;
    }
    if (!owned_file(&info)) {
        result = -EPERM;
        goto done;
    }
    is_owned = true;
    if (info.st_size < GB_ARTIFACT_HEADER ||
        (uint64_t)info.st_size > (uint64_t)GB_ARTIFACT_HEADER + UINT32_MAX + UINT32_MAX) {
        result = -EBADMSG;
        goto done;
    }
    result = copy_bytes(fd, destination, (uint64_t)info.st_size);
    if (result < 0)
        goto done;
    void *bytes = mmap(nullptr, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, destination, 0);
    if (bytes == MAP_FAILED) {
        result = -errno;
        goto done;
    }
    struct gb_artifact_view view;
    result = gb_artifact_verify(bytes, (size_t)info.st_size, identity, &view);
    (void)munmap(bytes, (size_t)info.st_size);
    if (!result)
        result = gb_artifact_seal(destination);
    if (!result) {
        /* Same-UID owners can refresh mtime on 0400 files even under noatime,
         * providing recency ordering for bounded LRU eviction. */
        (void)futimens(fd, nullptr);
    }
done:
    /* The open damaged inode cannot be recycled during the name comparison. */
    if (is_owned && (result == -EBADMSG || result == -ENOEXEC || result == -EPROTO))
        remove_damaged(directory, name, &info);
    if (close(fd) < 0 && !result)
        result = -errno;
    if (result < 0) {
        if (ftruncate(destination, 0) < 0)
            return -errno;
        return result;
    }
    return 1;
}

static int temporary_name(const struct stat *info, char name[64])
{
    int length = snprintf(name, 64, ".gb-tmp-%016" PRIxMAX "-%016" PRIxMAX, (uintmax_t)info->st_dev,
                          (uintmax_t)info->st_ino);
    return length < 0 || length >= 64 ? -EOVERFLOW : 0;
}

int gb_cache_publish(int directory, const struct gb_artifact_identity *identity, int artifact)
{
    if (!identity)
        return -EINVAL;
    int result = gb_cache_check_directory(directory);
    if (result < 0)
        return result;
    int seals = fcntl(artifact, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return -EPERM;
    struct stat info;
    if (fstat(artifact, &info) < 0)
        return -errno;
    if (info.st_size < GB_ARTIFACT_HEADER ||
        (uint64_t)info.st_size > (uint64_t)GB_ARTIFACT_HEADER + UINT32_MAX + UINT32_MAX)
        return -EINVAL;
    /* The compiler already verified/sealed the bytes. Check the publication
     * identity without hashing the complete code a second time. */
    uint8_t header[GB_ARTIFACT_HEADER];
    ssize_t n;
    do
        n = pread(artifact, header, sizeof(header), 0);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    if (n != (ssize_t)sizeof(header) || memcmp(header + 32, identity->runtime, 32) ||
        memcmp(header + 64, identity->source, 32) || memcmp(header + 96, identity->key, 32))
        return -ESTALE;
    int temporary = openat(directory, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (temporary < 0)
        return -errno;
    char temporary_path[64] = {}, final_path[69];
    bool linked = false, published = false;
    int guard = -1;
    result = copy_bytes(artifact, temporary, (uint64_t)info.st_size);
    if (result < 0)
        goto done;
    if (fchmod(temporary, 0400) < 0 || fsync(temporary) < 0) {
        result = -errno;
        goto done;
    }
    gb_artifact_name(identity->key, final_path);
    /* A link into a vacant name can only increase the size an admission scan sees. */
    guard = locked_directory(directory, LOCK_SH);
    if (guard < 0) {
        result = guard;
        goto done;
    }
    if (linkat(temporary, "", directory, final_path, AT_EMPTY_PATH) == 0) {
        published = true;
        goto done;
    }
    if (errno != EEXIST) {
        result = -errno;
        goto done;
    }
    /* Replacing a name can shrink it. Serialize replacement with admission and deletion. */
    result = acquire_lock(guard, LOCK_EX);
    if (result < 0)
        goto done;
    result = acquire_lock(temporary, LOCK_EX | LOCK_NB);
    if (result < 0)
        goto done;
    if (fstat(temporary, &info) < 0) {
        result = -errno;
        goto done;
    }
    result = temporary_name(&info, temporary_path);
    if (result < 0)
        goto done;
    if (linkat(temporary, "", directory, temporary_path, AT_EMPTY_PATH) < 0) {
        result = -errno;
        goto done;
    }
    linked = true;
    if (renameat(directory, temporary_path, directory, final_path) < 0) {
        result = -errno;
        goto done;
    }
    linked = false;
    published = true;
done:
    if (guard >= 0 && close(guard) < 0 && !result)
        result = -errno;
    if (linked && unlinkat(directory, temporary_path, 0) < 0 && !result)
        result = -errno;
    /* Synchronize directory metadata after releasing the namespace. */
    if (published && fsync(directory) < 0 && !result)
        result = -errno;
    if (close(temporary) < 0 && !result)
        result = -errno;
    return result;
}

int gb_cache_recover(int directory, uint64_t *removed)
{
    if (!removed)
        return -EINVAL;
    *removed = 0;
    int result = gb_cache_check_directory(directory);
    if (result < 0)
        return result;
    /* A fresh open file description prevents directory offsets from leaking
     * between inherited cache capabilities or concurrent maintenance passes. */
    int scan_fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan_fd < 0)
        return -errno;
    DIR *scan = fdopendir(scan_fd);
    if (!scan) {
        result = -errno;
        (void)close(scan_fd);
        return result;
    }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(scan);
        if (!entry) {
            if (errno)
                result = -errno;
            break;
        }
        if (strncmp(entry->d_name, ".gb-tmp-", 8))
            continue;
        int fd = openat(directory, entry->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            if (errno == ENOENT || errno == ELOOP)
                continue;
            result = -errno;
            break;
        }
        struct stat info, current;
        char expected[64];
        if (fstat(fd, &info) < 0)
            result = -errno;
        else if (!owned_file(&info))
            result = 0;
        else if ((result = temporary_name(&info, expected)) == 0 &&
                 !strcmp(expected, entry->d_name)) {
            if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
                if (errno != EWOULDBLOCK)
                    result = -errno;
            } else if (fstatat(directory, expected, &current, AT_SYMLINK_NOFOLLOW) < 0) {
                if (errno != ENOENT)
                    result = -errno;
            } else if (current.st_dev == info.st_dev && current.st_ino == info.st_ino) {
                /* Holding this inode prevents its number being reused. Every
                 * conforming publisher names a temporary by that exact identity. */
                if (unlinkat(directory, expected, 0) < 0) {
                    if (errno != ENOENT)
                        result = -errno;
                } else
                    ++*removed;
            }
        }
        if (close(fd) < 0 && !result)
            result = -errno;
        if (result < 0)
            break;
    }
    if (closedir(scan) < 0 && !result)
        result = -errno;
    if (*removed && fsync(directory) < 0 && !result)
        result = -errno;
    return result;
}

struct cache_entry {
    char name[69];
    uint64_t bytes;
    int64_t sec, nsec;
    bool preserved;
};

static bool artifact_filename(const char *name)
{
    for (unsigned i = 0; i < 64; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return !strcmp(name + 64, ".gba");
}

static int entry_age_order(const void *a, const void *b)
{
    const struct cache_entry *x = a, *y = b;
    if (x->preserved != y->preserved)
        return (int)x->preserved - (int)y->preserved;
    if (x->sec != y->sec)
        return (x->sec > y->sec) - (x->sec < y->sec);
    if (x->nsec != y->nsec)
        return (x->nsec > y->nsec) - (x->nsec < y->nsec);
    return strcmp(x->name, y->name);
}

int gb_cache_evict(int directory, uint64_t max_bytes, const struct gb_artifact_identity *preserve,
                   uint64_t *removed_files, uint64_t *removed_bytes)
{
    if (removed_files)
        *removed_files = 0;
    if (removed_bytes)
        *removed_bytes = 0;
    int result = gb_cache_check_directory(directory);
    if (result < 0)
        return result;
    int scan_fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan_fd < 0)
        return -errno;
    /* Shared owners can only introduce names. Every artifact present at entry remains
     * visible with the same size for this pass, so a below-quota result is exact there. */
    result = acquire_lock(scan_fd, LOCK_SH);
    if (result < 0) {
        (void)close(scan_fd);
        return result;
    }
    DIR *scan = fdopendir(scan_fd);
    if (!scan) {
        result = -errno;
        (void)close(scan_fd);
        return result;
    }
    char preserved_name[69] = {};
    if (preserve)
        gb_artifact_name(preserve->key, preserved_name);
    struct cache_entry *entries = nullptr;
    size_t count = 0, capacity = 0;
    /* A few sparse files can exceed UINT64_MAX even though every size fits in off_t. */
    unsigned _BitInt(128) total_bytes = 0;
    bool authoritative = false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(scan);
        if (!entry) {
            if (errno)
                result = -errno;
            break;
        }
        if (!artifact_filename(entry->d_name))
            continue;
        struct stat info;
        if (fstatat(directory, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno == ENOENT)
                continue;
            result = -errno;
            break;
        }
        if (!owned_file(&info) || info.st_size < 0)
            continue;
        uint64_t size = (uint64_t)info.st_size;
        total_bytes += size;
        if (!authoritative) {
            if (total_bytes > max_bytes) {
                /* The set may have grown, and flock conversion may release the shared lock.
                 * Rank the complete current namespace after acquiring exclusive ownership. */
                result = acquire_lock(scan_fd, LOCK_EX);
                if (result < 0)
                    break;
                rewinddir(scan);
                total_bytes = 0;
                authoritative = true;
            }
            continue;
        }
        if (count == capacity) {
            size_t next_capacity = capacity ? capacity * 2 : 32, alloc_bytes;
            if (next_capacity < capacity ||
                ckd_mul(&alloc_bytes, next_capacity, sizeof(*entries))) {
                result = -EOVERFLOW;
                break;
            }
            void *grown = realloc(entries, alloc_bytes);
            if (!grown) {
                result = -ENOMEM;
                break;
            }
            entries = grown;
            capacity = next_capacity;
        }
        struct cache_entry *slot = &entries[count++];
        memcpy(slot->name, entry->d_name, 69);
        slot->bytes = size;
        slot->sec = (int64_t)info.st_mtim.tv_sec;
        slot->nsec = (int64_t)info.st_mtim.tv_nsec;
        slot->preserved = preserve && !strcmp(entry->d_name, preserved_name);
    }
    uint64_t files = 0, bytes = 0;
    if (!result && total_bytes > max_bytes && count) {
        qsort(entries, count, sizeof(*entries), entry_age_order);
        for (size_t i = 0; i < count && total_bytes > max_bytes; ++i) {
            const struct cache_entry *e = &entries[i];
            if (e->preserved)
                break;
            if (unlinkat(directory, e->name, 0) < 0) {
                if (errno == ENOENT) {
                    total_bytes -= e->bytes;
                    continue;
                }
                result = -errno;
                break;
            }
            total_bytes -= e->bytes;
            ++files;
            if (ckd_add(&bytes, bytes, e->bytes))
                bytes = UINT64_MAX;
        }
    }
    if (closedir(scan) < 0 && !result)
        result = -errno;
    if (files && fsync(directory) < 0 && !result)
        result = -errno;
    free(entries);
    if (removed_files)
        *removed_files = files;
    if (removed_bytes)
        *removed_bytes = bytes;
    return result;
}
