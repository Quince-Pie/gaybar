#include "cache.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/magic.h>
#include <linux/mount.h>
#include <linux/nsfs.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fanotify.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

void gb_wall_cache_key(char name[static GB_WALL_CACHE_NAME], const struct gb_content_id *id,
                       unsigned width, unsigned height, unsigned fit, unsigned crop)
{
    static const char hex[] = "0123456789abcdef";
    memcpy(name, "v11-", 4);
    char *at = name + 4;
    for (size_t i = 0; i < sizeof(id->bytes); ++i) {
        *at++ = hex[id->bytes[i] >> 4];
        *at++ = hex[id->bytes[i] & 15];
    }
    size_t room = GB_WALL_CACHE_NAME - (size_t)(at - name);
    int n = snprintf(at, room, "-%x-%x-%x-%x.rgba", width, height, fit, fit ? 0 : crop);
    if (n < 0 || (size_t)n >= room)
        abort();
}
int gb_wall_cache_read(const struct gb_wall_cache *c, const char *name, size_t size)
{
    if (c->directory < 0)
        return -1;
    int fd = openat(c->directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return -1;
    struct statx st;
    if (statx(fd, "", AT_EMPTY_PATH, STATX_TYPE | STATX_SIZE, &st) || !S_ISREG(st.stx_mode) ||
        st.stx_size != size || (st.stx_attributes & STATX_ATTR_MOUNT_ROOT)) {
        close(fd);
        return -1;
    }
    /* A timestamp-only access should leave the size watch quiet. Linux reports
     * updating both timestamps to now as an attributes-only change. */
    (void)futimens(fd, nullptr);
    return fd;
}
static int provision(int fd, size_t size)
{
    if (fd < 0)
        return -1;
    int r;
    do
        r = posix_fallocate(fd, 0, (off_t)size);
    while (r == EINTR);
    if (!r)
        return fd;
    close(fd);
    errno = r;
    return -1;
}
int gb_wall_cache_allocate(const struct gb_wall_cache *c, size_t size, bool *disk)
{
    *disk = false;
    if (!size || size > INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    if (c->directory >= 0 && size <= c->high) {
        int fd = provision(openat(c->directory, ".", O_TMPFILE | O_CLOEXEC | O_RDWR, 0600), size);
        if (fd >= 0) {
            *disk = true;
            return fd;
        }
    }
    return provision(memfd_create("gaybar-wallpaper-image", MFD_CLOEXEC | MFD_NOEXEC_SEAL), size);
}
/* Small directories and short-lived workloads pay only for their physical
 * inventory. Repeated scans of thousands of entries amortize the notification
 * group, inode marks and the kernel grace period when the group is closed. */
enum { WATCH_AFTER_VISITS = 4096 };
struct gb_wall_cache_watch {
    int fd;
    size_t mark_budget, latest_size;
    int mount_fd;
    bool initial_mounts;
    uint64_t directory_inode, directory_mount;
    uint64_t *directories, *scratch;
    size_t directory_count, scratch_count;
    bool known, rebuild, established;
    char latest[GB_WALL_CACHE_NAME];
};
static size_t image_name_length(const char *name)
{
    size_t n = strnlen(name, GB_WALL_CACHE_NAME), version = 1;
    if (n < 8 || n >= GB_WALL_CACHE_NAME || name[0] != 'v')
        return 0;
    while (name[version] >= '0' && name[version] <= '9')
        ++version;
    return version > 1 && name[version] == '-' && !strcmp(name + n - 5, ".rgba") ? n : 0;
}
enum mount_shape { MOUNT_UNCERTAIN, MOUNT_DIRECTORY, MOUNT_OTHER };
static enum mount_shape classify_mount(const struct gb_wall_cache_watch *w, uint64_t id)
{
    /* statmount returns the attachment in this namespace. A pinned mount's root
     * inode cannot change type, even when it moves between directories. */
    alignas(struct statmount) char local[sizeof(struct statmount) + 256];
    void *storage = local;
    size_t length = sizeof(local);
    struct mnt_id_req req = {
        .size = MNT_ID_REQ_SIZE_VER0, .mnt_id = id, .param = STATMOUNT_MNT_POINT};
    enum mount_shape shape = MOUNT_UNCERTAIN;
    for (;;) {
        if (!syscall(SYS_statmount, &req, storage, length, 0))
            break;
        if (errno != EOVERFLOW)
            goto finish;
        if (ckd_mul(&length, length, 2))
            goto finish;
        if (storage != local)
            free(storage);
        storage = malloc(length);
        if (!storage)
            return MOUNT_UNCERTAIN;
    }
    struct statmount *m = storage;
    if (!(m->mask & STATMOUNT_MNT_POINT) || m->size < sizeof(*m) ||
        m->mnt_point >= m->size - sizeof(*m))
        goto finish;
    char *path = m->str + m->mnt_point;
    struct statx st;
    if (*path != '/' ||
        statx(AT_FDCWD, path, AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW,
              STATX_TYPE | STATX_MNT_ID_UNIQUE, &st) ||
        (st.stx_mask & (STATX_TYPE | STATX_MNT_ID_UNIQUE)) != (STATX_TYPE | STATX_MNT_ID_UNIQUE) ||
        st.stx_mnt_id != id)
        goto finish;
    if (S_ISDIR(st.stx_mode)) {
        shape = MOUNT_DIRECTORY;
        goto finish;
    }
    /* A movable nondirectory mount needs a fresh location check each time
     * its ID is present. Only a managed name in this exact directory matters. */
    char *leaf = strrchr(path, '/');
    if (!image_name_length(leaf + 1)) {
        shape = MOUNT_OTHER;
        goto finish;
    }
    *leaf = 0;
    if (!statx(AT_FDCWD, path[0] ? path : "/", AT_NO_AUTOMOUNT, STATX_INO | STATX_MNT_ID_UNIQUE,
               &st) &&
        (st.stx_mask & (STATX_INO | STATX_MNT_ID_UNIQUE)) == (STATX_INO | STATX_MNT_ID_UNIQUE) &&
        (st.stx_ino != w->directory_inode || st.stx_mnt_id != w->directory_mount))
        shape = MOUNT_OTHER;
finish:
    if (storage != local)
        free(storage);
    return shape;
}
/* Namespace marks are available to the owner of a mount namespace. Bind the
 * mark to the actual namespace of this cache mount. Ordinary desktop clients
 * use listmount's unique IDs without privilege or procfs. */
static int mount_events(uint64_t mount_id)
{
    int group = fanotify_init(FAN_CLOEXEC | FAN_NONBLOCK | FAN_REPORT_MNT, O_RDONLY);
    if (group < 0)
        return -1;
    int entry = open("/proc/thread-self/ns/mnt", O_RDONLY | O_CLOEXEC);
    if (entry >= 0) {
        uint64_t ns;
        struct mnt_id_req req = {
            .size = MNT_ID_REQ_SIZE_VER0, .mnt_id = mount_id, .param = STATMOUNT_MNT_NS_ID};
        struct statmount info;
        bool ok = !fanotify_mark(group, FAN_MARK_ADD | FAN_MARK_MNTNS,
                                 FAN_MNT_ATTACH | FAN_MNT_DETACH, entry, nullptr) &&
                  !ioctl(entry, NS_GET_MNTNS_ID, &ns) &&
                  !syscall(SYS_statmount, &req, &info, sizeof(info), 0) &&
                  (info.mask & STATMOUNT_MNT_NS_ID) && ns == info.mnt_ns_id;
        close(entry);
        if (ok)
            return group;
    }
    close(group);
    return -1;
}
static bool mount_inventory(struct gb_wall_cache_watch *w)
{
    if (w->mount_fd >= 0) {
        if (w->initial_mounts) {
            w->initial_mounts = false;
            return true;
        }
        alignas(8) char buf[4096];
        ssize_t n;
        do
            n = read(w->mount_fd, buf, sizeof(buf));
        while (n < 0 && errno == EINTR);
        if (n < 0 && errno == EAGAIN)
            return true;
        if (n <= 0) {
            close(w->mount_fd);
            w->mount_fd = -1;
            w->known = false;
            w->rebuild = true;
        } else {
            w->known = false;
            w->rebuild = true;
            return true;
        }
    }
    uint64_t local[32];
    uint64_t *ids = w->scratch ? w->scratch : local;
    size_t capacity = w->scratch ? w->scratch_count : sizeof(local) / sizeof(local[0]);
    struct mnt_id_req req = {.size = MNT_ID_REQ_SIZE_VER0, .mnt_id = w->directory_mount};
    ssize_t n;
    while ((n = syscall(SYS_listmount, &req, ids, capacity, 0)) >= 0 && (size_t)n == capacity) {
        if (ckd_mul(&capacity, capacity, 2))
            return false;
        uint64_t *grown = reallocarray(w->scratch, capacity, sizeof(*grown));
        if (!grown)
            return false;
        w->scratch = ids = grown;
        w->scratch_count = capacity;
    }
    if (n < 0)
        return false;
    size_t count = (size_t)n;
    if (count == w->directory_count &&
        (!count || !memcmp(ids, w->directories, count * sizeof(*ids))))
        return true;
    size_t saved = 0, known = 0;
    for (size_t i = 0; i < count; ++i) {
        while (known < w->directory_count && w->directories[known] < ids[i])
            ++known;
        if (known < w->directory_count && w->directories[known] == ids[i]) {
            ids[saved++] = ids[i];
        } else {
            enum mount_shape shape = classify_mount(w, ids[i]);
            if (shape == MOUNT_UNCERTAIN)
                return false;
            if (shape == MOUNT_DIRECTORY)
                ids[saved++] = ids[i];
        }
    }
    if (saved == w->directory_count &&
        (!saved || !memcmp(ids, w->directories, saved * sizeof(*ids))))
        return true;
    if (saved) {
        uint64_t *directory = reallocarray(w->directories, saved, sizeof(*directory));
        if (!directory)
            return false;
        w->directories = directory;
        memcpy(directory, ids, saved * sizeof(*directory));
    } else {
        free(w->directories);
        w->directories = nullptr;
    }
    w->directory_count = saved;
    return true;
}
void gb_wall_cache_finish(struct gb_wall_cache *c)
{
    if (c->watch) {
        if (c->watch->mount_fd >= 0)
            close(c->watch->mount_fd);
        if (c->watch->fd >= 0)
            close(c->watch->fd);
        free(c->watch->directories);
        free(c->watch->scratch);
        free(c->watch);
        c->watch = nullptr;
    }
    c->scan_visits = UINT_MAX;
}
static void watch_error(struct gb_wall_cache *c, int error)
{
    gb_wall_cache_finish(c);
    if (error != ENOSYS && error != EINVAL && error != EOPNOTSUPP && error != EPERM &&
        error != EACCES && error != ENODEV)
        c->scan_visits = 0;
}
static bool mark_directory(const struct gb_wall_cache *c)
{
    return !fanotify_mark(c->watch->fd, FAN_MARK_ADD | FAN_MARK_ONLYDIR,
                          FAN_CREATE | FAN_MOVED_TO | FAN_EVENT_ON_CHILD, c->directory, nullptr);
}
static void begin_watch(struct gb_wall_cache *c)
{
    if (c->scan_visits != WATCH_AFTER_VISITS)
        return;
    c->scan_visits = UINT_MAX;
    struct statfs fs;
    if (fstatfs(c->directory, &fs)) {
        watch_error(c, errno);
        return;
    }
    if (fs.f_type != EXT4_SUPER_MAGIC && fs.f_type != TMPFS_MAGIC)
        return;
    struct statx st;
    if (statx(c->directory, "", AT_EMPTY_PATH, STATX_INO | STATX_MNT_ID_UNIQUE, &st) ||
        (st.stx_mask & (STATX_INO | STATX_MNT_ID_UNIQUE)) != (STATX_INO | STATX_MNT_ID_UNIQUE))
        return;
    c->watch = calloc(1, sizeof(*c->watch));
    if (!c->watch) {
        c->scan_visits = 0;
        return;
    }
    c->watch->fd = -1;
    c->watch->directory_inode = st.stx_ino;
    c->watch->directory_mount = st.stx_mnt_id;
    c->watch->mount_fd = mount_events(st.stx_mnt_id);
    c->watch->initial_mounts = true;
    if (!mount_inventory(c->watch)) {
        watch_error(c, EAGAIN);
        return;
    }
    int fd = fanotify_init(FAN_CLOEXEC | FAN_NONBLOCK | FAN_REPORT_DFID_NAME | FAN_REPORT_FID,
                           O_RDONLY | O_CLOEXEC | O_LARGEFILE);
    if (fd < 0) {
        watch_error(c, errno);
        return;
    }
    c->watch->fd = fd;
    c->watch->rebuild = true;
}
static bool mark_image(struct gb_wall_cache *c, const char *name)
{
    if (!fanotify_mark(c->watch->fd, FAN_MARK_ADD | FAN_MARK_DONT_FOLLOW, FAN_MODIFY, c->directory,
                       name) ||
        errno == ENOENT)
        return true;
    watch_error(c, errno);
    return false;
}
static const char *event_name(const char *record, const struct fanotify_event_metadata *event)
{
    size_t offset = event->metadata_len;
    while (offset < event->event_len) {
        struct fanotify_event_info_header info;
        if (event->event_len - offset < sizeof(info))
            return nullptr;
        memcpy(&info, record + offset, sizeof(info));
        if (info.len < sizeof(info) || info.len > event->event_len - offset)
            return nullptr;
        if (info.info_type == FAN_EVENT_INFO_TYPE_DFID_NAME) {
            struct file_handle handle;
            size_t prefix = sizeof(struct fanotify_event_info_fid) + sizeof(handle);
            if (prefix >= info.len)
                return nullptr;
            memcpy(&handle, record + offset + sizeof(struct fanotify_event_info_fid),
                   sizeof(handle));
            if (handle.handle_bytes >= info.len - prefix)
                return nullptr;
            prefix += handle.handle_bytes;
            const char *name = record + offset + prefix;
            return memchr(name, 0, info.len - prefix) ? name : nullptr;
        }
        offset += info.len;
    }
    return nullptr;
}
static void account_arrival(struct gb_wall_cache *c, const char *name)
{
    if (!image_name_length(name))
        return;
    struct gb_wall_cache_watch *w = c->watch;
    if (!w->mark_budget || !w->known) {
        w->known = false;
        w->rebuild = true;
        return;
    }
    --w->mark_budget;
    /* A file can grow through an outside hard link or a previously opened fd.
     * Establish the inode mark before sampling the size of the current name. */
    if (!mark_image(c, name))
        return;
    struct stat st;
    if (fstatat(c->directory, name, &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT)
            w->known = false;
        return;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0)
        return;
    uintmax_t added = (uintmax_t)st.st_size;
    if (!strcmp(name, w->latest)) {
        if (added <= w->latest_size)
            return;
        added -= w->latest_size;
        if ((uintmax_t)st.st_size > SIZE_MAX) {
            w->known = false;
            return;
        }
        w->latest_size = (size_t)st.st_size;
    }
    if (ckd_add(&c->bytes, c->bytes, added))
        w->known = false;
}
/* The previous bound includes every then-live name. Removals cannot increase
 * it; each arriving name contributes its current size, including if the kernel
 * coalesced several events. Every in-place size change invalidates the bound. */
static void reconcile(struct gb_wall_cache *c)
{
    struct gb_wall_cache_watch *w = c->watch;
    if (!w || w->rebuild)
        return;
    if (!mount_inventory(w)) {
        watch_error(c, EAGAIN);
        return;
    }
    alignas(struct fanotify_event_metadata) char records[4096];
    for (bool consumed = false;; consumed = true) {
        ssize_t n;
        do
            n = read(w->fd, records, sizeof(records));
        while (n < 0 && errno == EINTR);
        if (n < 0 && errno == EAGAIN)
            return;
        if (n <= 0) {
            watch_error(c, n < 0 ? errno : EIO);
            return;
        }
        if (consumed) { /* Bound work under the publication lock even during a flood. */
            w->rebuild = true;
            w->known = false;
            return;
        }
        for (size_t i = 0; i < (size_t)n;) {
            struct fanotify_event_metadata event;
            if ((size_t)n - i < sizeof(event))
                goto invalid;
            memcpy(&event, records + i, sizeof(event));
            if (event.vers != FANOTIFY_METADATA_VERSION || event.metadata_len < sizeof(event) ||
                event.event_len < event.metadata_len || event.event_len > (size_t)n - i)
                goto invalid;
            if (event.fd >= 0)
                close(event.fd);
            if (event.mask & FAN_Q_OVERFLOW) {
                w->rebuild = true;
                w->known = false;
                return;
            }
            if (event.mask & FAN_MODIFY)
                w->known = false;
            if (event.mask & (FAN_CREATE | FAN_MOVED_TO)) {
                const char *name = event_name(records + i, &event);
                if (!name)
                    goto invalid;
                account_arrival(c, name);
                if (!c->watch || w->rebuild)
                    return;
            }
            i += event.event_len;
        }
    }
invalid:
    watch_error(c, EPROTO);
}

struct entry {
    char name[GB_WALL_CACHE_NAME];
    struct timespec touched;
    uintmax_t size;
};
static int oldest(const void *left, const void *right)
{
    const struct entry *x = left, *y = right;
    if (x->touched.tv_sec != y->touched.tv_sec)
        return x->touched.tv_sec < y->touched.tv_sec ? -1 : 1;
    if (x->touched.tv_nsec != y->touched.tv_nsec)
        return x->touched.tv_nsec < y->touched.tv_nsec ? -1 : 1;
    return strcmp(x->name, y->name);
}
static bool scan(struct gb_wall_cache *c, bool evict, size_t incoming)
{
    int fd = openat(c->directory, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return false;
    }
    bool enroll = c->watch && c->watch->rebuild;
    if (enroll) {
        struct gb_wall_cache_watch *w = c->watch;
        /* Dropping all marks also reclaims inodes which a caller hard-linked
         * elsewhere before their cache names were removed. Renew the directory
         * mark before enumerating any names to close the observation gap. */
        if ((w->established && fanotify_mark(w->fd, FAN_MARK_FLUSH, 0, AT_FDCWD, nullptr)) ||
            !mark_directory(c)) {
            watch_error(c, errno);
            enroll = false;
        } else {
            w->established = true;
        }
    }
    size_t carries = 0, count = 0, capacity = 0, live = 0;
    uintmax_t used = 0;
    size_t mount_space = c->high - incoming;
    struct entry *entries = nullptr;
    bool ok = false;
    for (;;) {
        errno = 0;
        const struct dirent *e = readdir(d);
        if (!e) {
            ok = !errno;
            break;
        }
        if (e->d_type != DT_REG && e->d_type != DT_UNKNOWN)
            continue;
        size_t n = image_name_length(e->d_name);
        if (!n)
            continue;
        if (enroll && !mark_image(c, e->d_name))
            enroll = false;
        struct statx st;
        if (statx(fd, e->d_name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
                  STATX_TYPE | STATX_SIZE | STATX_MTIME, &st)) {
            if (errno == ENOENT)
                continue;
            break;
        }
        if (!S_ISREG(st.stx_mode))
            continue;
        ++live;
        carries += ckd_add(&used, used, st.stx_size);
        if (st.stx_attributes & STATX_ATTR_MOUNT_ROOT) {
            if (c->watch && c->watch->mount_fd >= 0) {
                watch_error(c, EAGAIN);
                enroll = false;
            }
            if (st.stx_size > mount_space)
                break;
            mount_space -= (size_t)st.stx_size;
            continue;
        }
        if (!evict)
            continue;
        if (count == capacity) {
            size_t cap = capacity ? capacity * 2 : 16;
            if (cap <= capacity)
                break;
            struct entry *v = reallocarray(entries, cap, sizeof(*v));
            if (!v)
                break;
            entries = v;
            capacity = cap;
        }
        struct entry *v = entries + count++;
        v->size = st.stx_size;
        v->touched =
            (struct timespec){.tv_sec = st.stx_mtime.tv_sec, .tv_nsec = st.stx_mtime.tv_nsec};
        memcpy(v->name, e->d_name, n + 1);
    }
    if (ok && evict && count && (carries || used > c->high - incoming)) {
        qsort(entries, count, sizeof(*entries), oldest);
        size_t target = c->low > incoming ? c->low - incoming : 0;
        for (size_t i = 0; i < count && (carries || used > target); ++i)
            if (unlinkat(fd, entries[i].name, 0) == 0)
                carries -= ckd_sub(&used, used, entries[i].size);
    }
    closedir(d);
    free(entries);
    if (ok && enroll) {
        /* Geometric renewal bounds retained marks also under endless alias
         * churn. Growing inventories pay for their scans in the new arrivals. */
        c->watch->mark_budget = live ? live : 1;
        c->watch->rebuild = false;
    }
    if (ok && !evict && c->scan_visits < WATCH_AFTER_VISITS) {
        unsigned left = WATCH_AFTER_VISITS - c->scan_visits;
        c->scan_visits += live < left ? (unsigned)live : left;
    }
    c->bytes = carries || used > SIZE_MAX ? SIZE_MAX : (size_t)used;
    return ok && (!evict || (!carries && used <= c->high - incoming));
}
static void publish_locked(struct gb_wall_cache *c, int fd, const char *name, size_t size)
{
    struct stat entry;
    bool repair = false;
    if (!fstatat(c->directory, name, &entry, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(entry.st_mode) || (uintmax_t)entry.st_size == size)
            return;
        repair = true;
    } else if (errno != ENOENT) {
        return;
    }
    begin_watch(c);
    reconcile(c);
    bool known = c->watch && c->watch->known && !repair;
    if (c->watch)
        c->watch->known = false;
    if (repair && unlinkat(c->directory, name, 0))
        return;
    if (!known && !scan(c, false, size))
        return;
    if (c->bytes > c->high - size && !scan(c, true, size))
        return;
    if (linkat(fd, "", c->directory, name, AT_EMPTY_PATH) < 0)
        return;
    c->bytes += size;
    if (c->watch) {
        struct gb_wall_cache_watch *w = c->watch;
        w->known = true;
        size_t n = strnlen(name, sizeof(w->latest));
        if (n < sizeof(w->latest)) {
            memcpy(w->latest, name, n + 1);
            w->latest_size = size;
        } else {
            w->latest[0] = 0;
        }
    }
}
static bool published_winner(int directory, const char *name, size_t size)
{
    struct stat st;
    return !fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) &&
           st.st_size >= 0 && (uintmax_t)st.st_size == size;
}
void gb_wall_cache_publish(struct gb_wall_cache *c, int fd, const char *name, size_t size)
{
    if (c->directory < 0 || size > c->high)
        return;
    int r;
    do
        r = flock(c->directory, LOCK_EX | LOCK_NB);
    while (r < 0 && errno == EINTR);
    if (r < 0 && errno == EWOULDBLOCK && !published_winner(c->directory, name, size)) {
        do
            r = flock(c->directory, LOCK_EX);
        while (r < 0 && errno == EINTR);
    }
    if (!r) {
        publish_locked(c, fd, name, size);
        (void)flock(c->directory, LOCK_UN);
    }
}
