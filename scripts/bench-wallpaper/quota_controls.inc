#include <linux/fanotify.h>
#include <sys/fanotify.h>
#define NAME_EVENTS (FAN_CREATE | FAN_DELETE | FAN_MOVE | FAN_MODIFY)
enum {
    FORM_SCAN,
    FORM_INVALIDATE,
    FORM_UPPER,
    FORM_OWNER,
    FORM_LEDGER,
    FORM_PINNED_UPPER,
    FORM_PINNED_INVALIDATE
};
#define PINNED                                                                                     \
    (QUOTA_FORM == FORM_PINNED_UPPER || QUOTA_FORM == FORM_PINNED_INVALIDATE ||                    \
     QUOTA_FORM == FORM_OWNER || QUOTA_FORM == FORM_LEDGER)
#define UPPER (QUOTA_FORM == FORM_UPPER || QUOTA_FORM == FORM_PINNED_UPPER || QUOTA_METADATA_UPPER)
static bool managed(const char *name)
{
    size_t length = strnlen(name, GB_WALL_CACHE_NAME), version = 1;
    if (length < 8 || length >= GB_WALL_CACHE_NAME || name[0] != 'v')
        return false;
    while (name[version] >= '0' && name[version] <= '9')
        ++version;
    return version > 1 && name[version] == '-' && strcmp(name + length - 5, ".rgba") == 0;
}
static void start_notify(struct gb_wall_cache *c)
{
    if (c->notify || QUOTA_FORM == FORM_SCAN)
        return;
    c->notify = -1;
    int fd = fanotify_init(FAN_CLOEXEC | FAN_NONBLOCK | FAN_REPORT_DFID_NAME |
                               (PINNED ? FAN_REPORT_FID : 0),
                           O_RDONLY | O_CLOEXEC | O_LARGEFILE);
    if (fd < 0)
        return;
    if (fanotify_mark(fd, FAN_MARK_ADD | FAN_MARK_ONLYDIR,
                      (PINNED ? (FAN_CREATE | FAN_DELETE | FAN_MOVE) : NAME_EVENTS) |
                          FAN_EVENT_ON_CHILD,
                      c->directory, NULL)) {
        close(fd);
        return;
    }
    c->notify = fd + 1;
    c->enroll = PINNED;
}
static void mark_image(struct gb_wall_cache *c, const char *name)
{
    if (!PINNED || c->notify <= 0)
        return;
    if (fanotify_mark(c->notify - 1, FAN_MARK_ADD | FAN_MARK_DONT_FOLLOW, FAN_MODIFY, c->directory,
                      name) &&
        errno != ENOENT) {
        close(c->notify - 1);
        c->notify = -1;
        c->known = false;
    }
}
/* Directory membership and local writes are reported by name. Look up the
 * final name once it becomes relevant, even when the kernel combined events.
 * The previous upper bound already includes the last private publication. */
static void account_name(struct gb_wall_cache *c, const char *name, uint64_t mask)
{
    if (!c->known || !managed(name))
        return;
    if (PINNED && (mask & (FAN_CREATE | FAN_MOVED_TO)))
        mark_image(c, name);
    bool recent = !strcmp(name, c->last);
    if (mask & (FAN_CREATE | FAN_MODIFY | FAN_MOVED_TO)) {
        struct stat st;
        if (fstatat(c->directory, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno != ENOENT || !UPPER)
                c->known = false;
            return;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0) {
            if (!UPPER)
                c->known = false;
            return;
        }
        size_t bytes = (size_t)st.st_size;
        if (recent && bytes <= c->last_size)
            return;
        if (!UPPER) {
            c->known = false;
            return;
        }
        size_t added = recent ? bytes - c->last_size : bytes;
        if (ckd_add(&c->bytes, c->bytes, added))
            c->known = false;
        if (recent)
            c->last_size = bytes;
    } else if (!UPPER)
        c->known = false;
}
static void drain(struct gb_wall_cache *c)
{
    if (c->notify <= 0) {
        c->known = false;
        return;
    }
    alignas(struct fanotify_event_metadata) char buf[4096];
    for (;;) {
        ssize_t n = read(c->notify - 1, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return;
        if (n <= 0)
            break;
        size_t offset = 0;
        while (offset < (size_t)n) {
            struct fanotify_event_metadata *event = (void *)(buf + offset);
            if ((size_t)n - offset < sizeof(*event) || event->vers != FANOTIFY_METADATA_VERSION ||
                event->metadata_len < sizeof(*event) || event->event_len < event->metadata_len ||
                event->event_len > (size_t)n - offset)
                goto broken;
            if (event->fd >= 0)
                close(event->fd);
            if (event->mask & FAN_Q_OVERFLOW) {
                c->known = false;
                c->enroll = PINNED;
            } else if (PINNED && (event->mask & FAN_MODIFY)) {
                c->known = false;
                if (event->mask & (FAN_CREATE | FAN_MOVED_TO))
                    c->enroll = true;
            } else if (PINNED && !c->known && (event->mask & (FAN_CREATE | FAN_MOVED_TO)))
                c->enroll = true;
            else if ((event->mask & NAME_EVENTS) && c->known) {
                bool named = false;
                size_t a = event->metadata_len;
                while (a < event->event_len) {
                    struct fanotify_event_info_header *info = (void *)((char *)event + a);
                    if (event->event_len - a < sizeof(*info) || info->len < sizeof(*info) ||
                        info->len > event->event_len - a)
                        goto broken;
                    if (info->info_type == FAN_EVENT_INFO_TYPE_DFID_NAME) {
                        struct fanotify_event_info_fid *fid = (void *)info;
                        struct file_handle *f = (void *)fid->handle;
                        size_t used = sizeof(*fid) + sizeof(*f);
                        if (used >= info->len || f->handle_bytes >= info->len - used)
                            goto broken;
                        used += f->handle_bytes;
                        const char *name = (char *)info + used;
                        if (!memchr(name, 0, info->len - used))
                            goto broken;
                        account_name(c, name, event->mask);
                        named = true;
                    }
                    a += info->len;
                }
                if (!named)
                    c->known = false;
            }
            offset += event->event_len;
        }
        if (c->notify <= 0)
            return;
    }
broken:
    close(c->notify - 1);
    c->notify = -1;
    c->known = false;
}
static const char claim_name[] = ".gaybar-writer";
static const char ledger_name[] = ".gaybar-usage";
static bool matches(struct gb_wall_cache *c, const char *name)
{
    struct stat st;
    return c->claim > 0 && !fstatat(c->directory, name, &st, AT_SYMLINK_NOFOLLOW) &&
           st.st_dev == c->claim_device && st.st_ino == c->claim_inode;
}
static void clear_claim(struct gb_wall_cache *c)
{
    if (c->claim > 0)
        close(c->claim - 1);
    c->claim = 0;
}
static bool capture_claim(struct gb_wall_cache *c, int fd)
{
    if (fd < 0)
        return false;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() ||
        (st.st_mode & 077)) {
        close(fd);
        return false;
    }
    c->claim = fd + 1;
    c->claim_device = st.st_dev;
    c->claim_inode = st.st_ino;
    return true;
}
static bool claim_writer(struct gb_wall_cache *c)
{
    if (matches(c, claim_name))
        return true;
    c->known = false;
    clear_claim(c);
    struct stat old;
    if (!fstatat(c->directory, claim_name, &old, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(old.st_mode) || old.st_uid != geteuid() || old.st_nlink != 1 ||
            unlinkat(c->directory, claim_name, 0))
            return false;
    } else if (errno != ENOENT)
        return false;
    return capture_claim(c, openat(c->directory, claim_name,
                                   O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
}
static bool set_total(struct gb_wall_cache *c, uint64_t total)
{
    struct {
        uint64_t magic, value;
    } wire = {UINT64_C(0x3141544f55514247), total};
    ssize_t n;
    do
        n = pwrite(c->claim - 1, &wire, sizeof(wire), 0);
    while (n < 0 && errno == EINTR);
    return n == sizeof(wire);
}
static bool ledger(struct gb_wall_cache *c)
{
    if (!matches(c, ledger_name)) {
        clear_claim(c);
        c->known = false;
        int fd = openat(c->directory, ledger_name,
                        O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (!capture_claim(c, fd))
            return false;
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 1, .l_len = 1};
        if (!fcntl(fd, F_OFD_SETLK, &lock)) {
            if (!set_total(c, UINT64_MAX)) {
                clear_claim(c);
                return false;
            }
        } else if (errno != EAGAIN && errno != EACCES) {
            clear_claim(c);
            return false;
        }
        lock.l_type = F_RDLCK;
        if (fcntl(fd, F_OFD_SETLK, &lock)) {
            clear_claim(c);
            return false;
        }
    }
    struct {
        uint64_t magic, value;
    } wire;
    ssize_t n = pread(c->claim - 1, &wire, sizeof(wire), 0);
    if (n != sizeof(wire) || wire.magic != UINT64_C(0x3141544f55514247) ||
        wire.value > SIZE_MAX - 1)
        c->known = false;
    else if (c->known && (!QUOTA_METADATA_UPPER || c->bytes < wire.value))
        c->bytes = wire.value;
    return set_total(c, UINT64_MAX);
}
void gb_wall_cache_finish(struct gb_wall_cache *c)
{
    if (c->notify > 0)
        close(c->notify - 1);
    c->notify = 0;
    clear_claim(c);
    c->known = false;
}

struct entry {
    char name[GB_WALL_CACHE_NAME];
    struct timespec touched;
    size_t size;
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
    size_t used = 0, count = 0, capacity = 0;
    struct entry *entries = nullptr;
    bool ok = false;
    for (;;) {
        errno = 0;
        const struct dirent *e = readdir(d);
        if (!e) {
            ok = !errno;
            break;
        }
        size_t n = strlen(e->d_name);
        size_t version = 1;
        while (version < n && e->d_name[version] >= '0' && e->d_name[version] <= '9')
            ++version;
        if (n < 8 || n >= GB_WALL_CACHE_NAME || e->d_name[0] != 'v' || version == 1 ||
            e->d_name[version] != '-' || strcmp(e->d_name + n - 5, ".rgba"))
            continue;
        if (c->enroll)
            mark_image(c, e->d_name);
        struct stat st;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno == ENOENT)
                continue;
            break;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0)
            continue;
        if (!evict && !c->notify && c->visits < QUOTA_THRESHOLD)
            ++c->visits;
        if (ckd_add(&used, used, st.st_size))
            break;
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
        v->size = (size_t)st.st_size;
        v->touched = st.st_mtim;
        memcpy(v->name, e->d_name, n + 1);
    }
    if (ok && evict && count && used > c->high - incoming) {
        qsort(entries, count, sizeof(*entries), oldest);
        size_t target = c->low > incoming ? c->low - incoming : 0;
        for (size_t i = 0; i < count && used > target; ++i)
            if (unlinkat(fd, entries[i].name, 0) == 0)
                used -= entries[i].size;
    }
    closedir(d);
    free(entries);
    if (ok)
        c->enroll = false;
    c->bytes = used;
    return ok && (!evict || used <= c->high - incoming);
}

static void publish_locked(struct gb_wall_cache *c, int fd, const char *name, size_t size)
{
    struct stat entry;
    bool repair = false;
    if (!fstatat(c->directory, name, &entry, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(entry.st_mode) || (uintmax_t)entry.st_size == size)
            return;
        repair = true;
    } else if (errno != ENOENT)
        return;
    if (c->visits >= QUOTA_THRESHOLD)
        start_notify(c);
    drain(c);
    bool state_ok = true;
    if (QUOTA_FORM == FORM_OWNER)
        state_ok = claim_writer(c);
    if (QUOTA_FORM == FORM_LEDGER)
        state_ok = ledger(c);
    if (!state_ok)
        c->known = false;
    if (repair) {
        c->known = false;
        if (unlinkat(c->directory, name, 0))
            return;
    }
    if (!c->known && !scan(c, false, size))
        return;
    c->known = false;
    if (c->bytes > c->high - size && !scan(c, true, size))
        return;
    if (linkat(fd, "", c->directory, name, AT_EMPTY_PATH))
        return;
    c->bytes += size;
    if (QUOTA_FORM == FORM_LEDGER && state_ok)
        state_ok = set_total(c, c->bytes);
    c->known = state_ok && c->notify > 0;
    size_t length = strnlen(name, sizeof(c->last));
    if (length < sizeof(c->last)) {
        memcpy(c->last, name, length + 1);
        c->last_size = size;
    } else
        c->last[0] = 0;
}
