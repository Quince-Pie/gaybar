#include "clock.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

struct clock_ambient {
    int fd;
    int dirs[3];
    gb_source source;
    gb_ticket watch, cancel;
    bool cancelling, sample, has_custom_paths, disk_locale_seen, disk_locale_changed;
    char localtime_path[256];
    char locale_path[256];
    char initial_disk_locale[GB_CLOCK_LOCALE_MAX];
    char timezone[GB_CLOCK_TIMEZONE_MAX];
    char locale[GB_CLOCK_LOCALE_MAX];
    uint16_t timezone_length, locale_length;
};

RB_HEAD(clock_waits, gb_clock_wait);
struct gb_clock_queue {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    const void *owner;
    struct gb_clock_monitor monitor;
    struct clock_waits waits;
    struct gb_clock_wait *first, *immediate_head, *immediate_tail;
    struct gb_clock_observation observation;
    struct clock_ambient *ambient;
    gb_source source;
    gb_ticket watch, cancel;
    uint64_t epoch, retry_at, retry_delay;
    int error;
    bool stopping, sample, resample, arm, cancelling, immediate_turn;
};
/* Finite Linux deadlines end at INT64_MAX; UINT64_MAX means change-only.
 * The remaining value tags ready-list membership without another waiter field. */
static constexpr uint64_t immediate_deadline = UINT64_MAX - 1;
static bool pending(const struct gb_clock_queue *q)
{
    return q->first || q->immediate_head;
}
static thread_local unsigned char clock_queue_owner;
static int owned(const struct gb_clock_queue *q)
{
    return !q ? -EINVAL : q->owner != &clock_queue_owner ? -EXDEV : 0;
}
static int order(const struct gb_clock_wait *a, const struct gb_clock_wait *b)
{
    if (a->generation != b->generation)
        return (a->generation > b->generation) - (a->generation < b->generation);
    if (a->deadline != b->deadline)
        return (a->deadline > b->deadline) - (a->deadline < b->deadline);
    return ((uintptr_t)a > (uintptr_t)b) - ((uintptr_t)a < (uintptr_t)b);
}
RB_GENERATE_STATIC(clock_waits, gb_clock_wait, tree, order)
static int retry(struct gb_clock_queue *q, int error)
{
    if (error != -ENOMEM && error != -ENOSPC && error != -EAGAIN && error != -EINTR) {
        if (!q->error)
            q->error = error;
    }
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    if (!q->retry_delay)
        q->retry_delay = 1'000'000;
    if (ckd_add(&q->retry_at, now, q->retry_delay))
        q->retry_at = UINT64_MAX - 1;
    if (q->retry_delay < 64'000'000)
        q->retry_delay *= 2;
    return 0;
}

static bool valid_zone_name(const char *s, size_t n)
{
    if (!n || n >= GB_CLOCK_TIMEZONE_MAX || s[0] == '/' || s[0] == '.')
        return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7f)
            return false;
        if (c == '.' && i + 1 < n && s[i + 1] == '.')
            return false;
    }
    return true;
}

static bool extract_zoneinfo(const char *target, char out[GB_CLOCK_TIMEZONE_MAX], uint16_t *len)
{
    const char *found = nullptr, *cursor = target;
    while ((cursor = strstr(cursor, "zoneinfo/")) != nullptr) {
        found = cursor + 9;
        cursor += 9;
    }
    if (!found)
        return false;
    if (!strncmp(found, "posix/", 6))
        found += 6;
    else if (!strncmp(found, "right/", 6))
        found += 6;
    while (*found == '/')
        ++found;
    size_t n = strlen(found);
    while (n && (found[n - 1] == '\n' || found[n - 1] == '\r' || found[n - 1] == ' '))
        --n;
    if (!valid_zone_name(found, n))
        return false;
    memcpy(out, found, n);
    out[n] = 0;
    *len = (uint16_t)n;
    return true;
}

static void parent_directory(const char *path, char dir[256])
{
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) {
        memcpy(dir, "/", 2);
        return;
    }
    size_t n = (size_t)(slash - path);
    if (n >= 256)
        n = 255;
    memcpy(dir, path, n);
    dir[n] = 0;
}

static void resolve_timezone(struct clock_ambient *a, char out[GB_CLOCK_TIMEZONE_MAX],
                             uint16_t *len, char intermediate_dir[256])
{
    intermediate_dir[0] = 0;
    if (!a->has_custom_paths) {
        const char *tz = getenv("TZ");
        if (tz && *tz) {
            if (*tz == ':')
                ++tz;
            if (extract_zoneinfo(tz, out, len))
                return;
            size_t n = strlen(tz);
            if (valid_zone_name(tz, n)) {
                memcpy(out, tz, n + 1);
                *len = (uint16_t)n;
                return;
            }
        }
    }
    char current[512];
    size_t path_len = strlen(a->localtime_path);
    if (path_len < sizeof(current)) {
        memcpy(current, a->localtime_path, path_len + 1);
        for (unsigned hop = 0; hop < 8; ++hop) {
            char link_target[512];
            ssize_t n = readlink(current, link_target, sizeof(link_target) - 1);
            if (n <= 0)
                break;
            link_target[n] = 0;
            if (extract_zoneinfo(link_target, out, len))
                return;
            char resolved[512];
            if (link_target[0] == '/') {
                memcpy(resolved, link_target, (size_t)n + 1);
            } else {
                const char *slash = strrchr(current, '/');
                size_t prefix = slash ? (size_t)(slash - current) + 1 : 0;
                if (prefix + (size_t)n >= sizeof(resolved))
                    break;
                if (prefix)
                    memcpy(resolved, current, prefix);
                memcpy(resolved + prefix, link_target, (size_t)n + 1);
            }
            if (hop == 0)
                parent_directory(resolved, intermediate_dir);
            memcpy(current, resolved, strlen(resolved) + 1);
        }
    }
    if (!a->has_custom_paths) {
        int fd = open("/etc/timezone", O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd >= 0) {
            struct stat st;
            char buf[GB_CLOCK_TIMEZONE_MAX];
            ssize_t n =
                fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? read(fd, buf, sizeof(buf) - 1) : -1;
            (void)close(fd);
            if (n > 0) {
                size_t len_candidate = (size_t)n;
                while (len_candidate &&
                       (buf[len_candidate - 1] == '\n' || buf[len_candidate - 1] == '\r' ||
                        buf[len_candidate - 1] == ' '))
                    --len_candidate;
                if (valid_zone_name(buf, len_candidate)) {
                    memcpy(out, buf, len_candidate);
                    out[len_candidate] = 0;
                    *len = (uint16_t)len_candidate;
                    return;
                }
            }
        }
    }
    memcpy(out, "UTC", 4);
    *len = 3;
}

static bool normalize_locale_tag(const char *raw, size_t raw_len, char out[GB_CLOCK_LOCALE_MAX],
                                 uint16_t *len)
{
    while (raw_len && (*raw == ' ' || *raw == '"' || *raw == '\'')) {
        ++raw;
        --raw_len;
    }
    while (raw_len &&
           (raw[raw_len - 1] == ' ' || raw[raw_len - 1] == '"' || raw[raw_len - 1] == '\'' ||
            raw[raw_len - 1] == '\n' || raw[raw_len - 1] == '\r'))
        --raw_len;
    if (!raw_len)
        return false;
    size_t cut = 0;
    while (cut < raw_len && raw[cut] != '.' && raw[cut] != '@')
        ++cut;
    raw_len = cut;
    if (!raw_len)
        return false;
    if ((raw_len == 1 && raw[0] == 'C') || (raw_len == 5 && !memcmp(raw, "POSIX", 5))) {
        memcpy(out, "en-US", 6);
        *len = 5;
        return true;
    }
    if (raw_len >= GB_CLOCK_LOCALE_MAX)
        return false;
    for (size_t i = 0; i < raw_len; ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '_')
            out[i] = '-';
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '-')
            out[i] = (char)c;
        else
            return false;
    }
    out[raw_len] = 0;
    *len = (uint16_t)raw_len;
    return true;
}

static bool read_locale_file(const char *path, char out[GB_CLOCK_LOCALE_MAX], uint16_t *len)
{
    if (!path || !*path)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st;
    char buf[1024];
    ssize_t n = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? read(fd, buf, sizeof(buf) - 1) : -1;
    (void)close(fd);
    if (n <= 0)
        return false;
    buf[n] = 0;
    static const char *const keys[] = {"LC_ALL=", "LC_TIME=", "LANG="};
    for (unsigned k = 0; k < 3; ++k) {
        size_t key_len = strlen(keys[k]);
        const char *line = buf;
        while (*line) {
            while (*line == ' ' || *line == '\t')
                ++line;
            const char *end = strchr(line, '\n');
            size_t line_len = end ? (size_t)(end - line) : strlen(line);
            if (line_len > key_len && !memcmp(line, keys[k], key_len) &&
                normalize_locale_tag(line + key_len, line_len - key_len, out, len))
                return true;
            if (!end)
                break;
            line = end + 1;
        }
    }
    return false;
}

static void resolve_locale(struct clock_ambient *a, char out[GB_CLOCK_LOCALE_MAX], uint16_t *len)
{
    char disk[GB_CLOCK_LOCALE_MAX] = {};
    uint16_t disk_len = 0;
    bool has_disk = read_locale_file(a->locale_path, disk, &disk_len);
    if (!a->disk_locale_seen) {
        a->disk_locale_seen = true;
        if (has_disk)
            memcpy(a->initial_disk_locale, disk, (size_t)disk_len + 1);
    } else if (has_disk && strcmp(disk, a->initial_disk_locale) != 0)
        a->disk_locale_changed = true;
    if (has_disk && (a->has_custom_paths || a->disk_locale_changed)) {
        memcpy(out, disk, (size_t)disk_len + 1);
        *len = disk_len;
        return;
    }
    static const char *const env_keys[] = {"LC_ALL", "LC_TIME", "LANG"};
    for (unsigned i = 0; i < 3; ++i) {
        const char *val = getenv(env_keys[i]);
        if (val && *val && normalize_locale_tag(val, strlen(val), out, len))
            return;
    }
    if (has_disk) {
        memcpy(out, disk, (size_t)disk_len + 1);
        *len = disk_len;
        return;
    }
    memcpy(out, "en-US", 6);
    *len = 5;
}

static void refresh_ambient_watches(struct clock_ambient *a, const char *intermediate_dir)
{
    if (a->fd < 0)
        return;
    static constexpr uint32_t mask =
        IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_ATTRIB | IN_CLOSE_WRITE | IN_MODIFY | IN_ONLYDIR;
    char dir0[256], dir1[256];
    parent_directory(a->localtime_path, dir0);
    parent_directory(a->locale_path, dir1);
    const char *dirs[3] = {dir0, strcmp(dir1, dir0) ? dir1 : nullptr,
                           intermediate_dir && *intermediate_dir &&
                                   strcmp(intermediate_dir, dir0) && strcmp(intermediate_dir, dir1)
                               ? intermediate_dir
                               : nullptr};
    for (unsigned i = 0; i < 3; ++i) {
        if (!dirs[i])
            continue;
        int wd = inotify_add_watch(a->fd, dirs[i], mask);
        if (wd >= 0) {
            if (a->dirs[i] >= 0 && a->dirs[i] != wd)
                (void)inotify_rm_watch(a->fd, a->dirs[i]);
            a->dirs[i] = wd;
        }
    }
}

static int drain_ambient(struct gb_clock_queue *q, bool initial)
{
    struct clock_ambient *a = q->ambient;
    if (!a)
        return 0;
    if (!initial && a->fd >= 0) {
        alignas(struct inotify_event) uint8_t buf[1024];
        for (;;) {
            ssize_t n = read(a->fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (!n)
                break;
        }
    }
    char tz[GB_CLOCK_TIMEZONE_MAX] = {}, loc[GB_CLOCK_LOCALE_MAX] = {}, intermediate[256] = {};
    uint16_t tz_len = 0, loc_len = 0;
    resolve_timezone(a, tz, &tz_len, intermediate);
    resolve_locale(a, loc, &loc_len);
    refresh_ambient_watches(a, intermediate);
    bool diff = initial || tz_len != a->timezone_length || loc_len != a->locale_length ||
                memcmp(tz, a->timezone, tz_len) || memcmp(loc, a->locale, loc_len);
    memcpy(a->timezone, tz, (size_t)tz_len + 1);
    a->timezone_length = tz_len;
    memcpy(a->locale, loc, (size_t)loc_len + 1);
    a->locale_length = loc_len;
    a->sample = false;
    if (!initial && diff) {
        int r = gb_clock_monitor_invalidate(&q->monitor);
        if (r)
            return r;
        q->sample = q->arm = true;
    }
    return 0;
}

static int accept(void *context, const struct gb_io_event *event)
{
    struct gb_clock_queue *q = context;
    int r = owned(q);
    if (r)
        return r;
    if (event->context != q || event->owner != q->epoch || event->flags)
        return -EPROTO;
    struct clock_ambient *a = q->ambient;
    bool ambient_control = a && a->cancel && a->cancel == event->ticket;
    bool ambient_watch = !ambient_control && a && a->watch && a->watch == event->ticket;
    if (ambient_control || ambient_watch) {
        r = gb_reactor_retire(q->reactor, q->epoch, event->ticket);
        if (r)
            return r;
        if (ambient_control) {
            a->cancel = 0;
            if (a->watch && event->result < 0 && event->result != -ENOENT &&
                event->result != -EALREADY)
                return retry(q, event->result);
        } else {
            a->watch = 0;
            if (event->result == POLLIN)
                a->sample = true;
            else if (!(event->result == -ECANCELED &&
                       (a->cancelling || !pending(q) || q->stopping || q->error)))
                q->error = event->result < 0 ? event->result : -EIO;
            a->cancelling = false;
        }
        return 0;
    }
    bool control = q->cancel && q->cancel == event->ticket;
    if (!control && (!q->watch || q->watch != event->ticket))
        return -ESTALE;
    r = gb_reactor_retire(q->reactor, q->epoch, event->ticket);
    if (r)
        return r;
    if (control) {
        q->cancel = 0;
        if (q->watch && event->result < 0 && event->result != -ENOENT && event->result != -EALREADY)
            return retry(q, event->result);
    } else {
        q->watch = 0;
        if (event->result == POLLIN)
            q->sample = true;
        else if (!(event->result == -ECANCELED &&
                   (q->cancelling || !pending(q) || q->stopping || q->error)))
            q->error = event->result < 0 ? event->result : -EIO;
        q->cancelling = false;
    }
    return 0;
}
int gb_clock_queue_create(struct gb_clock_queue **out, struct gb_reactor *reactor, uint64_t epoch,
                          size_t budget)
{
    if (!out || !reactor || !epoch)
        return -EINVAL;
    *out = nullptr;
    if (budget < sizeof(struct gb_clock_queue))
        return -ENOSPC;
    struct gb_clock_queue *q = calloc(1, sizeof(*q));
    if (!q)
        return -ENOMEM;
    q->sink.accept = accept;
    q->owner = &clock_queue_owner;
    q->reactor = reactor;
    q->epoch = epoch;
    RB_INIT(&q->waits);
    int r = gb_clock_monitor_open(&q->monitor);
    if (!r)
        r = gb_reactor_source_duplicate(reactor, epoch, q->monitor.fd, &q->source);
    if (r) {
        (void)gb_clock_monitor_close(&q->monitor);
        free(q);
        return r;
    }
    *out = q;
    return 0;
}
int gb_clock_queue_validate(struct gb_clock_queue *q, uint64_t generation)
{
    int r = owned(q);
    if (r)
        return r;
    if (q->stopping || q->error)
        return q->error ? q->error : -ESHUTDOWN;
    return generation > q->monitor.generation ? -ESTALE : 0;
}
int gb_clock_queue_begin(struct gb_clock_queue *q, struct gb_clock_wait *wait, void *owner,
                         uint64_t generation, uint64_t deadline)
{
    int r = owned(q);
    if (r || !wait)
        return r ? r : -EINVAL;
    if (q->stopping || q->error)
        return q->error ? q->error : -ESHUTDOWN;
    if (wait->queue)
        return wait->queue == q ? -EALREADY : -EXDEV;
    if (generation > q->monitor.generation)
        return -ESTALE;
    if (deadline != UINT64_MAX && deadline > INT64_MAX)
        return -ERANGE;
    *wait = (struct gb_clock_wait){
        .generation = generation, .deadline = deadline, .queue = q, .owner = owner};
    if (!generation || generation < q->monitor.generation ||
        (generation == q->observation.generation && deadline <= q->observation.realtime)) {
        wait->deadline = immediate_deadline;
        wait->immediate.deadline = deadline;
        wait->immediate.previous = q->immediate_tail;
        if (q->immediate_tail)
            q->immediate_tail->immediate.next = wait;
        else
            q->immediate_head = wait;
        q->immediate_tail = wait;
    } else {
        if (RB_INSERT(clock_waits, &q->waits, wait))
            abort();
        if (!q->first || order(wait, q->first) < 0)
            q->first = wait;
    }
    q->sample = q->arm = true;
    return 0;
}
static void remove_wait(struct gb_clock_queue *q, struct gb_clock_wait *wait)
{
    if (wait->deadline == immediate_deadline) {
        if (wait->immediate.previous)
            wait->immediate.previous->immediate.next = wait->immediate.next;
        else
            q->immediate_head = wait->immediate.next;
        if (wait->immediate.next)
            wait->immediate.next->immediate.previous = wait->immediate.previous;
        else
            q->immediate_tail = wait->immediate.previous;
    } else {
        if (wait == q->first)
            q->first = RB_NEXT(clock_waits, &q->waits, wait);
        RB_REMOVE(clock_waits, &q->waits, wait);
    }
    wait->queue = nullptr;
    q->arm = true;
}
int gb_clock_queue_cancel(struct gb_clock_queue *q, struct gb_clock_wait *wait)
{
    int r = owned(q);
    if (r || !wait)
        return r ? r : -EINVAL;
    if (!wait->queue)
        return -ENOENT;
    if (wait->queue != q)
        return -EXDEV;
    if (wait->deadline == immediate_deadline) {
        if ((wait->immediate.previous ? wait->immediate.previous->immediate.next != wait
                                      : q->immediate_head != wait) ||
            (wait->immediate.next ? wait->immediate.next->immediate.previous != wait
                                  : q->immediate_tail != wait))
            return -ESTALE;
    } else if (RB_FIND(clock_waits, &q->waits, wait) != wait)
        return -ESTALE;
    remove_wait(q, wait);
    return 0;
}
static bool tree_ready(const struct gb_clock_queue *q)
{
    return q->first && (q->stopping || q->error ||
                        (!q->sample && q->observation.generation &&
                         (q->first->generation != q->observation.generation ||
                          q->first->deadline <= q->observation.realtime)));
}
static bool immediate_ready(const struct gb_clock_queue *q)
{
    const struct gb_clock_wait *w = q->immediate_head;
    return w && (q->stopping || q->error ||
                 (!q->sample && q->observation.generation &&
                  (!w->generation || w->generation != q->observation.generation ||
                   w->immediate.deadline <= q->observation.realtime)));
}
static bool ready(const struct gb_clock_queue *q)
{
    return tree_ready(q) || immediate_ready(q);
}
static int monitor_error(struct gb_clock_queue *q, int error)
{
    if (error == -EINTR) {
        q->sample = pending(q);
        return 0;
    }
    if (!q->error)
        q->error = error;
    q->arm = false;
    return 0;
}
int gb_clock_queue_progress(struct gb_clock_queue *q)
{
    int r = owned(q);
    if (r)
        return r;
    bool issue = true;
    if (q->retry_at) {
        uint64_t now;
        r = gb_sys_monotonic(&now);
        if (r)
            return r;
        issue = now >= q->retry_at;
        if (issue)
            q->retry_at = 0;
    }
    if (!pending(q) || q->stopping || q->error) {
        if (q->watch && !q->cancel && issue) {
            r = gb_reactor_cancel(q->reactor, q->epoch, q->watch, q, &q->cancel);
            if (r)
                return retry(q, r);
            q->cancelling = true;
            q->retry_delay = 0;
        }
        if (q->ambient && q->ambient->watch && !q->ambient->cancel && issue) {
            r = gb_reactor_cancel(q->reactor, q->epoch, q->ambient->watch, q, &q->ambient->cancel);
            if (r)
                return retry(q, r);
            q->ambient->cancelling = true;
            q->retry_delay = 0;
        }
        if (q->arm) {
            r = gb_clock_monitor_arm(&q->monitor, UINT64_MAX);
            if (r)
                return monitor_error(q, r);
            q->arm = false;
        }
        if (!pending(q)) {
            q->sample = q->resample = false;
            if (q->ambient)
                q->ambient->sample = false;
        }
        return 0;
    }
    if (q->ambient && q->ambient->sample) {
        r = drain_ambient(q, false);
        if (r)
            return monitor_error(q, r);
    }
    if (q->resample && !ready(q))
        q->sample = true;
    if (q->sample || gb_clock_monitor_pending(&q->monitor)) {
        if (q->ambient) {
            r = drain_ambient(q, false);
            if (r)
                return monitor_error(q, r);
        }
        r = gb_clock_monitor_observe(&q->monitor, &q->observation);
        if (r)
            return monitor_error(q, r);
        q->sample = q->resample = false;
        q->arm = true;
    }
    if (q->immediate_head && !immediate_ready(q)) {
        /* Admission's cached observation can precede a backwards clock step.
         * Retain the actual target in the inactive tree-link storage and move
         * at most one no-longer-due request back to the deadline tree. */
        struct gb_clock_wait *w = q->immediate_head;
        uint64_t deadline = w->immediate.deadline;
        remove_wait(q, w);
        w->queue = q;
        w->deadline = deadline;
        if (RB_INSERT(clock_waits, &q->waits, w))
            abort();
        if (!q->first || order(w, q->first) < 0)
            q->first = w;
        return 0;
    }
    if (ready(q))
        return 0;
    if (q->arm) {
        r = gb_clock_monitor_arm(&q->monitor, q->first->deadline);
        if (r)
            return monitor_error(q, r);
        q->arm = false;
        if (gb_clock_monitor_pending(&q->monitor)) {
            q->sample = true;
            return 0;
        }
    }
    if (!q->watch && !q->cancel && issue) {
        r = gb_reactor_watch(q->reactor, q->epoch, q->source, POLLIN, false, q, &q->watch);
        if (r)
            return retry(q, r);
        q->retry_delay = 0;
    }
    if (q->ambient && q->ambient->source && !q->ambient->watch && !q->ambient->cancel && issue) {
        r = gb_reactor_watch(q->reactor, q->epoch, q->ambient->source, POLLIN, false, q,
                             &q->ambient->watch);
        if (r)
            return retry(q, r);
        q->retry_delay = 0;
    }
    return 0;
}
int gb_clock_queue_observe(struct gb_clock_queue *q, struct gb_clock_observation *observation)
{
    int r = owned(q);
    if (r || !observation)
        return r ? r : -EINVAL;
    if (q->stopping || q->error)
        return q->error ? q->error : -ESHUTDOWN;
    if (q->ambient) {
        r = drain_ambient(q, false);
        if (r) {
            (void)monitor_error(q, r);
            return r;
        }
    }
    bool preserve = ready(q);
    r = gb_clock_monitor_observe(&q->monitor, observation);
    if (r) {
        (void)monitor_error(q, r);
        return r;
    }
    if (!preserve) {
        q->observation = *observation;
        q->sample = q->resample = false;
    } else
        q->resample = pending(q);
    q->arm = true;
    return 0;
}
int gb_clock_queue_next(struct gb_clock_queue *q, struct gb_clock_wait **wait,
                        struct gb_clock_observation *observation, int *status)
{
    int r = owned(q);
    if (r || !wait || !observation || !status)
        return r ? r : -EINVAL;
    if (!ready(q))
        return 0;
    bool immediate = immediate_ready(q) && (!tree_ready(q) || q->immediate_turn);
    struct gb_clock_wait *next = immediate ? q->immediate_head : q->first;
    q->immediate_turn = !immediate;
    *status = q->error ? q->error : q->stopping ? -ECANCELED : 0;
    *observation = *status ? (struct gb_clock_observation){} : q->observation;
    if (!*status)
        observation->changes = !next->generation                             ? 0
                               : next->generation != observation->generation ? GB_CLOCK_CHANGED
                                                                             : GB_CLOCK_DEADLINE;
    remove_wait(q, next);
    *wait = next;
    return 1;
}
int gb_clock_queue_wait_deadline(const struct gb_clock_queue *q, uint64_t upper, uint64_t *out)
{
    int r = owned(q);
    if (r || !out)
        return r ? r : -EINVAL;
    uint64_t next = UINT64_MAX;
    bool ambient_sample = q->ambient && q->ambient->sample;
    bool ambient_need_watch =
        q->ambient && q->ambient->source && !q->ambient->watch && !q->ambient->cancel;
    bool ambient_need_cancel = q->ambient && q->ambient->watch && !q->ambient->cancel;
    if (ready(q) || q->arm || q->immediate_head ||
        (pending(q) &&
         (q->sample || q->resample || ambient_sample || gb_clock_monitor_pending(&q->monitor))))
        next = 0;
    else if ((q->first && ((!q->watch && !q->cancel) || ambient_need_watch) && !q->stopping &&
              !q->error) ||
             ((!pending(q) || q->stopping || q->error) &&
              ((q->watch && !q->cancel) || ambient_need_cancel)))
        next = q->retry_at;
    *out = next < upper ? next : upper;
    return 0;
}
int gb_clock_queue_stop(struct gb_clock_queue *q)
{
    int r = owned(q);
    if (!r) {
        q->stopping = true;
        q->arm = true;
    }
    return r;
}
bool gb_clock_queue_idle(const struct gb_clock_queue *q)
{
    return q && !pending(q) && !q->watch && !q->cancel &&
           (!q->ambient || (!q->ambient->watch && !q->ambient->cancel));
}
bool gb_clock_queue_ready(const struct gb_clock_queue *q)
{
    return q && ready(q);
}
size_t gb_clock_queue_allocation(const struct gb_clock_queue *q)
{
    return q ? sizeof(*q) + (q->ambient ? sizeof(*q->ambient) : 0) : 0;
}
int gb_clock_queue_enable_ambient(struct gb_clock_queue *q, const char *localtime_path,
                                  const char *locale_path)
{
    int r = owned(q);
    if (r)
        return r;
    if (q->stopping || q->error)
        return q->error ? q->error : -ESHUTDOWN;
    const char *tz_path = localtime_path && *localtime_path ? localtime_path : "/etc/localtime";
    const char *loc_path = locale_path && *locale_path ? locale_path : "/etc/locale.conf";
    size_t tz_len = strlen(tz_path), loc_len = strlen(loc_path);
    if (tz_len >= 256 || loc_len >= 256 || tz_path[0] != '/' || loc_path[0] != '/')
        return -EINVAL;
    bool custom = (localtime_path && *localtime_path) || (locale_path && *locale_path);
    if (q->ambient) {
        if (!custom)
            return 0;
        if (q->ambient->watch || q->ambient->cancel)
            return -EBUSY;
        for (unsigned i = 0; i < 3; ++i)
            if (q->ambient->dirs[i] >= 0) {
                (void)inotify_rm_watch(q->ambient->fd, q->ambient->dirs[i]);
                q->ambient->dirs[i] = -1;
            }
        memcpy(q->ambient->localtime_path, tz_path, tz_len + 1);
        memcpy(q->ambient->locale_path, loc_path, loc_len + 1);
        q->ambient->has_custom_paths = custom;
        q->ambient->disk_locale_seen = false;
        q->ambient->disk_locale_changed = false;
        q->ambient->initial_disk_locale[0] = 0;
        return drain_ambient(q, false);
    }
    struct clock_ambient *a = calloc(1, sizeof(*a));
    if (!a)
        return -ENOMEM;
    a->fd = -1;
    a->dirs[0] = a->dirs[1] = a->dirs[2] = -1;
    a->has_custom_paths = custom;
    memcpy(a->localtime_path, tz_path, tz_len + 1);
    memcpy(a->locale_path, loc_path, loc_len + 1);
    a->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (a->fd >= 0) {
        r = gb_reactor_source_duplicate(q->reactor, q->epoch, a->fd, &a->source);
        if (r) {
            (void)close(a->fd);
            free(a);
            return r;
        }
    }
    q->ambient = a;
    (void)drain_ambient(q, true);
    return 0;
}
int gb_clock_queue_ambient_metadata(const struct gb_clock_queue *q, struct gb_bytes *timezone,
                                    struct gb_bytes *locale)
{
    int r = owned(q);
    if (r)
        return r;
    if (!q->ambient)
        return -ENODATA;
    if (timezone)
        *timezone =
            (struct gb_bytes){(const uint8_t *)q->ambient->timezone, q->ambient->timezone_length};
    if (locale)
        *locale = (struct gb_bytes){(const uint8_t *)q->ambient->locale, q->ambient->locale_length};
    return 0;
}
int gb_clock_queue_destroy(struct gb_clock_queue **out)
{
    if (!out || !*out)
        return out ? 0 : -EINVAL;
    struct gb_clock_queue *q = *out;
    int r = owned(q);
    if (r)
        return r;
    if (!gb_clock_queue_idle(q))
        return -EBUSY;
    int ambient_released = 0, ambient_closed = 0;
    if (q->ambient) {
        if (q->ambient->source)
            ambient_released = gb_reactor_source_release(q->reactor, q->epoch, q->ambient->source);
        if (q->ambient->fd >= 0 && close(q->ambient->fd) < 0)
            ambient_closed = -errno;
        free(q->ambient);
    }
    r = gb_reactor_source_release(q->reactor, q->epoch, q->source);
    int closed = gb_clock_monitor_close(&q->monitor);
    free(q);
    *out = nullptr;
    return r ? r : ambient_released ? ambient_released : closed ? closed : ambient_closed;
}
