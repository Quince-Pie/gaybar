#include "clock.h"
#include <errno.h>
#include <stdckdint.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static thread_local unsigned char clock_owner;
enum : uint32_t {
    NOTIFICATIONS = GB_CLOCK_DEADLINE | GB_CLOCK_CHANGED,
    RETRY_READ = 1u << 30,
    NEEDS_ARM = 1u << 31
};
static int owned(const struct gb_clock_monitor *m)
{
    if (!m)
        return -EINVAL;
    if (m->owner != &clock_owner)
        return m->owner ? -EXDEV : -ESHUTDOWN;
    return m->generation ? 0 : -EOVERFLOW;
}
static int changed(struct gb_clock_monitor *m)
{
    m->pending |= GB_CLOCK_CHANGED | NEEDS_ARM;
    if (++m->generation == 0)
        return -EOVERFLOW;
    return 0;
}
static int collect(struct gb_clock_monitor *m)
{
    uint64_t expirations;
    m->pending &= ~RETRY_READ;
    ssize_t n = read(m->fd, &expirations, sizeof(expirations));
    if (n < 0) {
        if (errno == EAGAIN)
            return 0;
        if (errno == EINTR)
            m->pending |= RETRY_READ;
        return errno == ECANCELED ? changed(m) : -errno;
    }
    if (n != sizeof(expirations) || !expirations)
        return -EPROTO;
    m->pending |= GB_CLOCK_DEADLINE;
    return 0;
}
static int set_deadline(struct gb_clock_monitor *m, uint64_t deadline)
{
    struct itimerspec setting = {};
    if (deadline != UINT64_MAX) {
        uint64_t finite = deadline ? deadline : 1;
        setting.it_value.tv_sec = (time_t)(finite / 1'000'000'000);
        setting.it_value.tv_nsec = (long)(finite % 1'000'000'000);
    }
    int r = timerfd_settime(m->fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &setting, nullptr);
    if (r < 0 && errno != ECANCELED)
        return -errno;
    /* ECANCELED reports the previous offset change, but Linux has still
     * installed the new deadline. Never retry it as an uncommitted syscall. */
    m->deadline = deadline;
    if (r < 0 && (r = changed(m)))
        return r;
    m->pending &= ~NEEDS_ARM;
    /* Disarming resets ticks without clearing cancellation state in Linux
     * 6.18. Read even then: a now-unreadable cancellation must remain local work. */
    return collect(m);
}
int gb_clock_monitor_open(struct gb_clock_monitor *m)
{
    if (!m)
        return -EINVAL;
    if (m->owner)
        return -EBUSY;
    int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct gb_clock_monitor candidate = {.owner = &clock_owner, .generation = 1, .fd = fd};
    int r = set_deadline(&candidate, UINT64_MAX);
    if (r) {
        (void)close(fd);
        return r;
    }
    *m = candidate;
    return 0;
}
int gb_clock_monitor_arm(struct gb_clock_monitor *m, uint64_t deadline)
{
    int r = owned(m);
    if (r)
        return r;
    if (deadline != UINT64_MAX && deadline > INT64_MAX)
        return -ERANGE;
    r = collect(m);
    if (r || (m->deadline == deadline && !(m->pending & NEEDS_ARM)))
        return r;
    return set_deadline(m, deadline);
}
static int sample(clockid_t clock, uint64_t *out)
{
    struct timespec now;
    if (clock_gettime(clock, &now))
        return -errno;
    uint64_t ns;
    if (now.tv_sec < 0 || now.tv_nsec < 0 || now.tv_nsec >= 1'000'000'000 ||
        ckd_mul(&ns, (uint64_t)now.tv_sec, UINT64_C(1'000'000'000)) ||
        ckd_add(&ns, ns, (uint64_t)now.tv_nsec))
        return -ERANGE;
    *out = ns;
    return 0;
}
static int observe(struct gb_clock_monitor *m, struct gb_clock_observation *out, bool only_pending)
{
    int r = owned(m);
    if (r || !out)
        return r ? r : -EINVAL;
    r = collect(m);
    if (r || (only_pending && !(m->pending & NOTIFICATIONS)))
        return r;
    struct gb_clock_observation next = {.generation = m->generation,
                                        .changes = m->pending & NOTIFICATIONS};
    r = sample(CLOCK_MONOTONIC, &next.monotonic_before);
    if (!r)
        r = sample(CLOCK_REALTIME, &next.realtime);
    if (!r)
        r = sample(CLOCK_BOOTTIME, &next.boottime);
    if (!r)
        r = sample(CLOCK_MONOTONIC, &next.monotonic_after);
    if (r)
        return r;
    if (next.monotonic_after < next.monotonic_before)
        return -EPROTO;
    *out = next;
    m->pending &= ~NOTIFICATIONS;
    return only_pending ? 1 : 0;
}
int gb_clock_monitor_observe(struct gb_clock_monitor *m, struct gb_clock_observation *out)
{
    return observe(m, out, false);
}
int gb_clock_monitor_next(struct gb_clock_monitor *m, struct gb_clock_observation *out)
{
    return observe(m, out, true);
}
bool gb_clock_monitor_pending(const struct gb_clock_monitor *m)
{
    return m && (m->pending & (NOTIFICATIONS | RETRY_READ));
}
int gb_clock_monitor_invalidate(struct gb_clock_monitor *m)
{
    int r = owned(m);
    return r ? r : changed(m);
}
int gb_clock_formatted_read(struct gb_bytes bytes, struct gb_clock_observation *observation,
                            struct gb_bytes *tz_out, struct gb_bytes *locale_out)
{
    if (!observation || !bytes.data || bytes.length < GB_CLOCK_OBSERVATION_BYTES)
        return -GB_EPROTO;
    int r = gb_clock_observation_read(observation,
                                      (struct gb_bytes){bytes.data, GB_CLOCK_OBSERVATION_BYTES});
    if (r)
        return r;
    struct gb_bytes tz = {}, loc = {};
    if (bytes.length > GB_CLOCK_OBSERVATION_BYTES) {
        if (bytes.length < GB_CLOCK_OBSERVATION_BYTES + GB_CLOCK_METADATA_HEADER ||
            bytes.length > GB_CLOCK_FORMATTED_MAX_BYTES)
            return -GB_EPROTO;
        const uint8_t *meta = bytes.data + GB_CLOCK_OBSERVATION_BYTES;
        uint32_t tz_len = (uint32_t)meta[0] | ((uint32_t)meta[1] << 8);
        uint32_t loc_len = (uint32_t)meta[2] | ((uint32_t)meta[3] << 8);
        if (tz_len > GB_CLOCK_TIMEZONE_MAX || loc_len > GB_CLOCK_LOCALE_MAX ||
            GB_CLOCK_OBSERVATION_BYTES + GB_CLOCK_METADATA_HEADER + tz_len + loc_len !=
                bytes.length)
            return -GB_EPROTO;
        const uint8_t *text = meta + GB_CLOCK_METADATA_HEADER;
        tz = (struct gb_bytes){tz_len ? text : nullptr, tz_len};
        loc = (struct gb_bytes){loc_len ? text + tz_len : nullptr, loc_len};
    }
    if (tz_out)
        *tz_out = tz;
    if (locale_out)
        *locale_out = loc;
    return 0;
}
int gb_clock_monitor_close(struct gb_clock_monitor *m)
{
    if (!m)
        return -EINVAL;
    if (!m->owner)
        return 0;
    if (m->owner != &clock_owner)
        return -EXDEV;
    int r = close(m->fd) ? -errno : 0;
    *m = (struct gb_clock_monitor){.fd = -1};
    return r;
}
