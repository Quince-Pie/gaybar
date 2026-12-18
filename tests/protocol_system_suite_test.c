#include "app/wallpaper.h"
#include "broker/compute.h"
#include "protocol/action.h"
#include "protocol/clock.h"
#include "protocol/error.h"
#include "protocol/frame.h"
#include "reactor/reactor.h"
#include "support.h"
#include "system/address_space.h"
#include "system/clock.h"
#include "system/epoch.h"
#include "system/signals.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

extern int __real_timerfd_create(int clock, int flags);
extern int __real_timerfd_settime(int fd, int flags, const struct itimerspec *value,
                                  struct itimerspec *old);
extern int __real_open(const char *path, int flags, ...);
extern ssize_t __real_read(int fd, void *data, size_t size);
extern ssize_t __real_write(int fd, const void *bytes, size_t count);
extern int __real_close(int fd);
extern int __real_clock_gettime(clockid_t clock, struct timespec *out);
extern long __real_sysconf(int name);
extern int __real_getrlimit(int kind, struct rlimit *out);
extern int __real_setrlimit(int kind, const struct rlimit *value);

/* ---- Hook state (strictly gated per subtest) ----------------------------- */

#if defined(__clang__) || defined(__GNUC__)
#define GB_NO_SANITIZE __attribute__((no_sanitize("address", "undefined")))
#else
#define GB_NO_SANITIZE
#endif

static bool clock_hooks_active, clock_scripted;
static int clock_target_fd = -1;
static int read_results[8], read_count, read_at, sample_fail, set_error, create_error,
    clock_close_error;
static unsigned samples, sets, clock_closes;
static struct timespec sample_values[4];

static _Atomic bool signals_pause_write, signals_entered, signals_release_write, signals_closing,
    signals_stop_thread;
static _Atomic int signals_target_fd = -1;

static bool aspace_hooks_active;
static const char *aspace_before = "10 1 2 3 4 5 6\n", *aspace_after_text;
static size_t aspace_position, aspace_chunk = 64;
static long aspace_page_size = 4096;
static struct rlimit aspace_inherited = {RLIM_INFINITY, RLIM_INFINITY}, aspace_installed;
static int aspace_open_error, aspace_read_error, aspace_close_error, aspace_get_error,
    aspace_set_error;
static bool aspace_interrupted, aspace_set, aspace_fail_after;
static unsigned aspace_opens, aspace_closes, aspace_writes;

int __wrap_timerfd_create(int clock, int flags);
GB_NO_SANITIZE int __wrap_timerfd_create(int clock, int flags)
{
    if (!clock_hooks_active)
        return __real_timerfd_create(clock, flags);
    CHECK(clock == CLOCK_REALTIME && flags == (TFD_NONBLOCK | TFD_CLOEXEC));
    if (create_error) {
        errno = create_error;
        return -1;
    }
    int fd = __real_timerfd_create(clock, flags);
    if (fd >= 0)
        clock_target_fd = fd;
    return fd;
}

int __wrap_timerfd_settime(int fd, int flags, const struct itimerspec *value,
                           struct itimerspec *old);
GB_NO_SANITIZE int __wrap_timerfd_settime(int fd, int flags, const struct itimerspec *value,
                                          struct itimerspec *old)
{
    if (!clock_hooks_active)
        return __real_timerfd_settime(fd, flags, value, old);
    ++sets;
    CHECK(flags == (TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET) && !old &&
          !value->it_interval.tv_sec && !value->it_interval.tv_nsec);
    if (set_error && set_error != ECANCELED) {
        errno = set_error;
        return -1;
    }
    int r = __real_timerfd_settime(fd, flags, value, old);
    if (!r && set_error) {
        errno = set_error;
        return -1;
    }
    return r;
}

int __wrap_open(const char *path, int flags, ...);
GB_NO_SANITIZE int __wrap_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (aspace_hooks_active && !strcmp(path, "/proc/self/statm")) {
        CHECK(flags == (O_RDONLY | O_CLOEXEC));
        ++aspace_opens;
        if (aspace_open_error) {
            errno = aspace_open_error;
            return -1;
        }
        aspace_position = 0;
        return 123;
    }
    return __real_open(path, flags, mode);
}

ssize_t __wrap_read(int fd, void *data, size_t size);
GB_NO_SANITIZE ssize_t __wrap_read(int fd, void *data, size_t size)
{
    if (aspace_hooks_active && fd == 123) {
        if (aspace_interrupted) {
            aspace_interrupted = false;
            errno = EINTR;
            return -1;
        }
        if (aspace_read_error || (aspace_fail_after && aspace_set)) {
            errno = aspace_read_error ? aspace_read_error : EIO;
            return -1;
        }
        const char *text = aspace_set && aspace_after_text ? aspace_after_text : aspace_before;
        size_t count = strlen(text) - aspace_position;
        if (count > aspace_chunk)
            count = aspace_chunk;
        if (count > size)
            count = size;
        memcpy(data, text + aspace_position, count);
        aspace_position += count;
        return (ssize_t)count;
    }
    if (clock_hooks_active && fd == clock_target_fd) {
        CHECK(size == sizeof(uint64_t));
        if (!clock_scripted)
            return __real_read(fd, data, size);
        int r = read_at < read_count ? read_results[read_at++] : -EAGAIN;
        if (r < 0) {
            errno = -r;
            return -1;
        }
        uint64_t one = 1;
        memcpy(data, &one, sizeof(one));
        return r;
    }
    return __real_read(fd, data, size);
}

ssize_t __wrap_write(int fd, const void *bytes, size_t count);
GB_NO_SANITIZE ssize_t __wrap_write(int fd, const void *bytes, size_t count)
{
    int target = atomic_load(&signals_target_fd);
    if (target >= 0 && fd == target && atomic_load(&signals_pause_write)) {
        atomic_store(&signals_entered, true);
        while (!atomic_load(&signals_release_write))
            atomic_signal_fence(memory_order_seq_cst);
    }
    return __real_write(fd, bytes, count);
}

int __wrap_close(int fd);
GB_NO_SANITIZE int __wrap_close(int fd)
{
    if (aspace_hooks_active && fd == 123) {
        ++aspace_closes;
        if (aspace_close_error) {
            errno = aspace_close_error;
            return -1;
        }
        return 0;
    }
    if (clock_hooks_active && fd == clock_target_fd) {
        ++clock_closes;
        clock_target_fd = -1;
        int r = __real_close(fd);
        if (!r && clock_close_error) {
            errno = clock_close_error;
            return -1;
        }
        return r;
    }
    return __real_close(fd);
}

int __wrap_clock_gettime(clockid_t clock, struct timespec *out);
GB_NO_SANITIZE int __wrap_clock_gettime(clockid_t clock, struct timespec *out)
{
    if (!clock_hooks_active)
        return __real_clock_gettime(clock, out);
    unsigned index = samples++ % 4;
    const clockid_t expected[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME, CLOCK_MONOTONIC};
    if (!clock_scripted) {
        /* test_now() / test_deadline() call CLOCK_MONOTONIC directly; only
         * gb_clock_monitor_observe / next run the 4-sample sequence. */
        return __real_clock_gettime(clock, out);
    }
    CHECK(clock == expected[index]);
    if (sample_fail == (int)index + 1) {
        errno = EIO;
        return -1;
    }
    *out = sample_values[index];
    return 0;
}

long __wrap_sysconf(int name);
GB_NO_SANITIZE long __wrap_sysconf(int name)
{
    if (aspace_hooks_active && name == _SC_PAGESIZE)
        return aspace_page_size;
    return __real_sysconf(name);
}

int __wrap_getrlimit(int kind, struct rlimit *out);
GB_NO_SANITIZE int __wrap_getrlimit(int kind, struct rlimit *out)
{
    if (aspace_hooks_active && kind == RLIMIT_AS) {
        if (aspace_get_error) {
            errno = aspace_get_error;
            return -1;
        }
        *out = aspace_inherited;
        return 0;
    }
    return __real_getrlimit(kind, out);
}

int __wrap_setrlimit(int kind, const struct rlimit *value);
GB_NO_SANITIZE int __wrap_setrlimit(int kind, const struct rlimit *value)
{
    if (aspace_hooks_active && kind == RLIMIT_AS) {
        ++aspace_writes;
        if (aspace_set_error) {
            errno = aspace_set_error;
            return -1;
        }
        aspace_installed = *value;
        aspace_set = true;
        return 0;
    }
    return __real_setrlimit(kind, value);
}

/* ---- 1. Protocol wire codecs (action, compute, clock, frame) ------------- */

static void test_action_protocol(void)
{
    uint8_t image[256];
    gb_put_u32(image, 4);
    memcpy(image + 4, "seek", 4);
    uint32_t length;
    CHECK(gb_config_encode_u64(image + 8, sizeof(image) - 8, GB_BYTES_LITERAL("position_ns"),
                               UINT64_MAX, &length) == 0);
    struct gb_action action;
    CHECK(gb_action_open(&action, (struct gb_bytes){image, length + 8}) == 0);
    CHECK(action.name.length == 4 && !memcmp(action.name.data, "seek", 4));
    uint32_t id;
    uint64_t value;
    CHECK(gb_config_find(&action.arguments, 0, GB_BYTES_LITERAL("position_ns"), &id) == 0 &&
          gb_config_u64(&action.arguments, id, &value) == 0 && value == UINT64_MAX);
    struct gb_action saved = action;
    alignas(struct gb_action) uint8_t alias[512];
    memcpy(alias + 16, image, length + 8);
    CHECK(gb_action_open((struct gb_action *)alias, (struct gb_bytes){alias + 16, length + 8}) ==
          -GB_EINVAL);
    CHECK(gb_action_open((struct gb_action *)(alias + 32),
                         (struct gb_bytes){alias + 16, length + 8}) == -GB_EINVAL);
    CHECK(!memcmp(alias + 16, image, length + 8));
    for (uint32_t n = 0; n < length + 8; ++n) {
        CHECK(gb_action_open(&action, (struct gb_bytes){image, n}) < 0);
        CHECK(action.image.data == saved.image.data && action.image.length == saved.image.length &&
              action.name.data == saved.name.data && action.name.length == saved.name.length &&
              action.arguments.image.data == saved.arguments.image.data);
    }
    image[4] = 0xff;
    CHECK(gb_action_open(&action, (struct gb_bytes){image, length + 8}) == -GB_EPROTO);
    image[4] = 0;
    CHECK(gb_action_open(&action, (struct gb_bytes){image, length + 8}) == -GB_EPROTO);
    gb_put_u32(image, UINT32_MAX);
    CHECK(gb_action_open(&action, (struct gb_bytes){image, length + 8}) == -GB_EPROTO);
    uint8_t encoded[GB_ACTION_RESULT_BYTES];
    for (uint32_t outcome = GB_ACTION_SUCCEEDED; outcome <= GB_ACTION_NOT_EXECUTED; ++outcome) {
        struct gb_action_result result = {(enum gb_action_outcome)outcome,
                                          outcome == GB_ACTION_SUCCEEDED ? 0 : -GB_EIO, UINT64_MAX};
        CHECK(gb_action_result_valid(&result));
        gb_action_result_write(encoded, &result);
        struct gb_action_result decoded;
        CHECK(gb_action_result_read(&decoded, (struct gb_bytes){encoded, sizeof(encoded)}) == 0 &&
              decoded.outcome == result.outcome && decoded.status == result.status &&
              decoded.detail == result.detail);
        gb_put_u32(encoded + 4, outcome == GB_ACTION_SUCCEEDED ? 1u : 0u);
        CHECK(gb_action_result_read(&decoded, (struct gb_bytes){encoded, sizeof(encoded)}) < 0 &&
              decoded.outcome == result.outcome && decoded.status == result.status &&
              decoded.detail == result.detail);
    }
    gb_put_u32(encoded, UINT32_MAX);
    struct gb_action_result result;
    CHECK(gb_action_result_read(&result, (struct gb_bytes){encoded, sizeof(encoded)}) < 0);
}

static void test_compute_scheduling(void)
{
    struct gb_compute s = {.share = 0.25,
                           .target_ns = 1'000'000,
                           .estimate = 32000,
                           .start_wall = 100,
                           .start_cpu = 300,
                           .offered = 32000};
    CHECK(gb_compute_due(&s, false) == UINT64_MAX && !gb_compute_due(&s, true));
    gb_compute_charge(&s, 2000300);
    CHECK(s.charged == 2000000 && s.eligible == 8000100);
    gb_compute_report(&s, 32000, UINT32_MAX, 9000000);
    CHECK(s.estimate == 16000 && gb_compute_due(&s, false) == 9000000 &&
          gb_compute_due(&s, true) == 8000100);
    gb_compute_report(&s, 19, 0, 0);
    CHECK(s.estimate == 16000 && gb_compute_due(&s, false) == UINT64_MAX);
    s.share = 1;
    s.start_cpu = 123;
    s.offered = UINT32_MAX;
    gb_compute_charge(&s, 124);
    gb_compute_report(&s, UINT32_MAX, 19, 1000);
    CHECK(!s.eligible && s.estimate == UINT32_MAX && gb_compute_due(&s, false) == 1000);
    s.target_ns = 1;
    s.charged = UINT64_MAX;
    s.offered = 1;
    gb_compute_report(&s, 1, 1, 0);
    CHECK(s.estimate == 1);
    s.share = DBL_MIN;
    gb_compute_charge(&s, 124);
    CHECK(s.eligible == UINT64_MAX - 1);
    s.share = 0.75;
    s.start_cpu = 0;
    s.start_wall = 1;
    gb_compute_charge(&s, 1);
    CHECK(s.eligible == 3);
    s.start_wall = UINT64_MAX - 3;
    gb_compute_charge(&s, 100);
    CHECK(s.eligible == UINT64_MAX - 1);
}

static void test_clock_and_frame_wire(void)
{
    const struct gb_clock_observation value = {.realtime = UINT64_MAX,
                                               .monotonic_before = 17,
                                               .boottime = 9,
                                               .monotonic_after = 21,
                                               .generation = UINT64_MAX,
                                               .changes = GB_CLOCK_DEADLINE | GB_CLOCK_CHANGED};
    uint8_t bytes[GB_CLOCK_OBSERVATION_BYTES];
    memset(bytes, 0xff, sizeof(bytes));
    gb_clock_observation_write(bytes, &value);
    CHECK(!gb_get_u32(bytes + 44) && gb_get_u64(bytes) == UINT64_MAX &&
          gb_get_u64(bytes + 8) == 17 && gb_get_u64(bytes + 16) == 9 &&
          gb_get_u64(bytes + 24) == 21 && gb_get_u64(bytes + 32) == UINT64_MAX &&
          gb_get_u32(bytes + 40) == 3);
    struct gb_clock_observation decoded;
    CHECK(!gb_clock_observation_read(&decoded, (struct gb_bytes){bytes, sizeof(bytes)}) &&
          decoded.realtime == value.realtime && decoded.monotonic_before == 17 &&
          decoded.boottime == 9 && decoded.monotonic_after == 21 &&
          decoded.generation == value.generation && decoded.changes == 3);
    for (uint32_t length = 0; length < sizeof(bytes); ++length) {
        decoded = (struct gb_clock_observation){.generation = 123};
        CHECK(gb_clock_observation_read(&decoded, (struct gb_bytes){bytes, length}) == -GB_EPROTO &&
              decoded.generation == 123);
    }
    const uint32_t offsets[] = {24, 32, 40, 44};
    for (unsigned i = 0; i < 4; ++i) {
        gb_clock_observation_write(bytes, &value);
        if (i < 2)
            gb_put_u64(bytes + offsets[i], 0);
        else
            gb_put_u32(bytes + offsets[i], 4);
        decoded = (struct gb_clock_observation){.generation = 123};
        CHECK(gb_clock_observation_read(&decoded, (struct gb_bytes){bytes, sizeof(bytes)}) ==
                  -GB_EPROTO &&
              decoded.generation == 123);
    }
    CHECK(gb_clock_observation_read(&decoded, (struct gb_bytes){nullptr, sizeof(bytes)}) ==
          -GB_EPROTO);

    uint8_t request[GB_FRAME_REQUEST_HEADER + 2 * GB_FRAME_TARGET_BYTES] = {};
    gb_put_u64(request, 17);
    gb_put_u64(request + 8, 77);
    gb_put_u64(request + 16, 4);
    gb_put_u32(request + 24, 2);
    const struct gb_frame_target targets[2] = {{0, 99, UINT64_MAX, 0}, {7, 13, 8, UINT64_MAX}};
    for (unsigned i = 0; i < 2; ++i)
        gb_frame_target_write(request + GB_FRAME_REQUEST_HEADER + i * GB_FRAME_TARGET_BYTES,
                              &targets[i]);
    struct gb_frame_request fdec;
    CHECK(!gb_frame_request_read(&fdec, (struct gb_bytes){request, sizeof(request)}) &&
          fdec.capability == 17 && fdec.source == 77 && fdec.generation == 4 && fdec.count == 2);
    for (uint32_t length = 0; length < sizeof(request); ++length) {
        struct gb_frame_request out = {.capability = 555};
        CHECK(gb_frame_request_read(&out, (struct gb_bytes){request, length}) == -GB_EPROTO &&
              out.capability == 555);
    }
    gb_put_u32(request + 24, UINT32_MAX);
    CHECK(gb_frame_request_read(&fdec, (struct gb_bytes){request, sizeof(request)}) == -GB_EPROTO);
    gb_put_u32(request + 24, 2);
    gb_put_u32(request + 28, 1);
    CHECK(!gb_frame_request_read(&fdec, (struct gb_bytes){request, sizeof(request)}) &&
          fdec.update == GB_FRAME_PATCH);
    gb_put_u32(request + 28, 2);
    CHECK(gb_frame_request_read(&fdec, (struct gb_bytes){request, sizeof(request)}) == -GB_EPROTO);
    uint8_t target[GB_FRAME_TARGET_BYTES];
    gb_frame_target_write(target, &targets[1]);
    struct gb_frame_target actual;
    CHECK(!gb_frame_target_read(&actual, target) && actual.table == 7 &&
          actual.deadline == UINT64_MAX);
    gb_put_u64(target + 16, GB_FRAME_DROP);
    CHECK(!gb_frame_target_read(&actual, target) && actual.deadline == GB_FRAME_DROP);
    gb_put_u64(target + 16, (uint64_t)INT64_MAX + 1);
    actual.cookie = 123;
    CHECK(gb_frame_target_read(&actual, target) == -GB_ERANGE && actual.cookie == 123);
    gb_put_u64(target + 16, 0);
    gb_put_u32(target, UINT32_MAX);
    CHECK(gb_frame_target_read(&actual, target) == -GB_ERANGE);

    uint8_t fresult[GB_FRAME_RESULT_HEADER + 2 * GB_FRAME_RESULT_BYTES] = {};
    const struct gb_clock_observation observation = {.realtime = UINT64_MAX,
                                                     .monotonic_before = 5,
                                                     .monotonic_after = 9,
                                                     .boottime = 12,
                                                     .generation = 4,
                                                     .changes = GB_CLOCK_CHANGED};
    gb_clock_observation_write(fresult, &observation);
    gb_put_u32(fresult + GB_CLOCK_OBSERVATION_BYTES, 2);
    for (unsigned i = 0; i < 2; ++i) {
        const struct gb_frame_result_entry entry = {i, 9 - i, 999, i ? -GB_ESTALE : 0};
        gb_frame_result_entry_write(fresult + GB_FRAME_RESULT_HEADER + i * GB_FRAME_RESULT_BYTES,
                                    &entry);
    }
    struct gb_frame_result batch;
    CHECK(!gb_frame_result_read(&batch, (struct gb_bytes){fresult, sizeof(fresult)}) &&
          batch.count == 2 && batch.observation.realtime == UINT64_MAX);
    struct gb_frame_result_entry entry;
    CHECK(!gb_frame_result_entry(&batch, 1, &entry) && entry.status == -GB_ESTALE &&
          entry.tag == 8);
    for (uint32_t length = 0; length < sizeof(fresult); ++length) {
        struct gb_frame_result out = {.count = 555};
        CHECK(gb_frame_result_read(&out, (struct gb_bytes){fresult, length}) == -GB_EPROTO &&
              out.count == 555);
    }
    uint8_t copy[sizeof(fresult)];
    const uint32_t bad_words[] = {32,
                                  44,
                                  GB_CLOCK_OBSERVATION_BYTES + 4,
                                  GB_FRAME_RESULT_HEADER,
                                  GB_FRAME_RESULT_HEADER + 16,
                                  GB_FRAME_RESULT_HEADER + 20};
    for (unsigned i = 0; i < sizeof(bad_words) / sizeof(*bad_words); ++i) {
        memcpy(copy, fresult, sizeof(copy));
        gb_put_u32(copy + bad_words[i], i == 0 ? 0 : i == 3 ? UINT32_MAX : 1);
        struct gb_frame_result out = {.count = 555};
        CHECK(gb_frame_result_read(&out, (struct gb_bytes){copy, sizeof(copy)}) == -GB_EPROTO &&
              out.count == 555);
    }
}

/* ---- 2. Concurrent epoch allocator --------------------------------------- */

enum { EPOCH_THREADS = 8, EPOCH_BATCHES = 5000 };
struct epoch_interval {
    uint64_t first, count;
};
static struct epoch_interval epoch_ranges[EPOCH_THREADS * EPOCH_BATCHES];
static struct gb_epoch_allocator epoch_allocator;
static _Atomic bool epoch_start;

static void *epoch_worker(void *argument)
{
    size_t thread = (size_t)argument;
    while (!atomic_load_explicit(&epoch_start, memory_order_acquire)) {
    }
    for (unsigned i = 0; i < EPOCH_BATCHES; ++i) {
        uint64_t count = 1 + (i + thread) % 7;
        CHECK(gb_epoch_reserve(&epoch_allocator, count,
                               &epoch_ranges[thread * EPOCH_BATCHES + i].first) == 0);
        epoch_ranges[thread * EPOCH_BATCHES + i].count = count;
    }
    return nullptr;
}

static int epoch_order(const void *a, const void *b)
{
    uint64_t x = ((const struct epoch_interval *)a)->first;
    uint64_t y = ((const struct epoch_interval *)b)->first;
    return (x > y) - (x < y);
}

static void test_epochs(void)
{
    gb_epoch_init(&epoch_allocator, UINT64_MAX - 2);
    uint64_t value = 9;
    CHECK(gb_epoch_reserve(&epoch_allocator, 4, &value) == -EOVERFLOW && value == 9);
    CHECK(gb_epoch_reserve(&epoch_allocator, 2, &value) == 0 && value == UINT64_MAX - 2);
    CHECK(gb_epoch_reserve(&epoch_allocator, 1, &value) == 0 && value == UINT64_MAX);
    value = 9;
    CHECK(gb_epoch_reserve(&epoch_allocator, 1, &value) == -EOVERFLOW && value == 9 &&
          gb_epoch_reserve(&epoch_allocator, 0, &value) == -EINVAL && value == 9);
    gb_epoch_init(&epoch_allocator, 1);
    atomic_store_explicit(&epoch_start, false, memory_order_relaxed);
    pthread_t threads[EPOCH_THREADS];
    for (size_t i = 0; i < EPOCH_THREADS; ++i)
        CHECK(pthread_create(&threads[i], nullptr, epoch_worker, (void *)i) == 0);
    atomic_store_explicit(&epoch_start, true, memory_order_release);
    for (unsigned i = 0; i < EPOCH_THREADS; ++i)
        CHECK(pthread_join(threads[i], nullptr) == 0);
    qsort(epoch_ranges, EPOCH_THREADS * EPOCH_BATCHES, sizeof(struct epoch_interval), epoch_order);
    uint64_t next = 1;
    for (unsigned i = 0; i < EPOCH_THREADS * EPOCH_BATCHES; ++i) {
        CHECK(epoch_ranges[i].first == next);
        next += epoch_ranges[i].count;
    }
    CHECK(atomic_load_explicit(&epoch_allocator.next, memory_order_relaxed) == next);
}

/* ---- 3. System clock monitor (scripted faults + live io_uring) ----------- */

static void clock_response(int first, int second)
{
    read_results[0] = first;
    read_results[1] = second;
    read_at = 0;
    read_count = 2;
}

static void clock_reset(void)
{
    read_count = read_at = sample_fail = set_error = create_error = clock_close_error = 0;
    samples = sets = clock_closes = 0;
    sample_values[0] = (struct timespec){10, 2};
    sample_values[1] = (struct timespec){100, 3};
    sample_values[2] = (struct timespec){20, 4};
    sample_values[3] = (struct timespec){10, 5};
}

static void *foreign_clock_thread(void *owner)
{
    struct gb_clock_monitor *m = owner;
    struct gb_clock_observation out;
    CHECK(gb_clock_monitor_observe(m, &out) == -EXDEV &&
          gb_clock_monitor_arm(m, UINT64_MAX) == -EXDEV && gb_clock_monitor_close(m) == -EXDEV);
    return nullptr;
}

static void test_clock_monitor(void)
{
    clock_hooks_active = true;
    clock_scripted = true;
    clock_reset();
    struct gb_clock_monitor m = {};
    create_error = EMFILE;
    CHECK(gb_clock_monitor_open(&m) == -EMFILE && !m.owner && !clock_closes);
    create_error = 0;
    set_error = EIO;
    CHECK(gb_clock_monitor_open(&m) == -EIO && !m.owner && clock_closes == 1);
    set_error = 0;
    CHECK(!gb_clock_monitor_open(&m) && m.generation == 1 && m.deadline == UINT64_MAX);
    CHECK(gb_clock_monitor_open(&m) == -EBUSY);
    struct gb_clock_observation out = {.generation = 900}, original = out;
    CHECK(!gb_clock_monitor_next(&m, &out) && !samples && out.generation == 900);
    clock_response(-ECANCELED, -EAGAIN);
    CHECK(gb_clock_monitor_next(&m, &out) == 1 && out.changes == GB_CLOCK_CHANGED &&
          out.generation == 2 && out.realtime == 100'000'000'003 &&
          out.monotonic_before == 10'000'000'002 && out.boottime == 20'000'000'004 &&
          out.monotonic_after == 10'000'000'005 && !gb_clock_monitor_pending(&m));
    unsigned before = sets;
    CHECK(!gb_clock_monitor_arm(&m, UINT64_MAX) && sets == before + 1);
    CHECK(!gb_clock_monitor_arm(&m, UINT64_MAX) && sets == before + 1);
    CHECK(gb_clock_monitor_arm(&m, (uint64_t)INT64_MAX + 1) == -ERANGE);
    set_error = ECANCELED;
    CHECK(!gb_clock_monitor_arm(&m, INT64_MAX) && m.deadline == INT64_MAX && m.generation == 3 &&
          gb_clock_monitor_pending(&m));
    set_error = 0;
    CHECK(gb_clock_monitor_next(&m, &out) == 1 && out.generation == 3 &&
          out.changes == GB_CLOCK_CHANGED);
    before = sets;
    CHECK(!gb_clock_monitor_arm(&m, INT64_MAX) && sets == before);
    clock_response(-EAGAIN, -ECANCELED);
    CHECK(!gb_clock_monitor_arm(&m, UINT64_MAX) && gb_clock_monitor_pending(&m));
    CHECK(gb_clock_monitor_next(&m, &out) == 1 && out.generation == 4);
    clock_response(8, -EINTR);
    CHECK(gb_clock_monitor_arm(&m, INT64_MAX) == -EINTR && m.deadline == INT64_MAX &&
          gb_clock_monitor_pending(&m));
    CHECK(gb_clock_monitor_next(&m, &out) == 1 && out.changes == GB_CLOCK_DEADLINE);
    clock_response(-EINTR, -EAGAIN);
    out = original;
    CHECK(gb_clock_monitor_next(&m, &out) == -EINTR && out.generation == 900 &&
          gb_clock_monitor_pending(&m));
    CHECK(!gb_clock_monitor_next(&m, &out) && !gb_clock_monitor_pending(&m));
    for (int i = 1; i <= 4; ++i) {
        samples = 0;
        sample_fail = i;
        clock_response(8, -EAGAIN);
        out = original;
        CHECK(gb_clock_monitor_next(&m, &out) == -EIO && !memcmp(&out, &original, sizeof(out)) &&
              gb_clock_monitor_pending(&m));
        samples = 0;
        sample_fail = 0;
        CHECK(gb_clock_monitor_next(&m, &out) == 1 && out.changes == GB_CLOCK_DEADLINE);
    }
    samples = 0;
    sample_values[1].tv_nsec = 1'000'000'000;
    CHECK(gb_clock_monitor_observe(&m, &out) == -ERANGE);
    samples = 0;
    sample_values[1] = (struct timespec){-1, 0};
    CHECK(gb_clock_monitor_observe(&m, &out) == -ERANGE);
    samples = 0;
    sample_values[1] = (struct timespec){INT64_MAX, 0};
    CHECK(gb_clock_monitor_observe(&m, &out) == -ERANGE);
    samples = 0;
    sample_values[1] = (struct timespec){100, 0};
    sample_values[3].tv_sec = 9;
    CHECK(gb_clock_monitor_observe(&m, &out) == -EPROTO);
    clock_response(0, -EAGAIN);
    CHECK(gb_clock_monitor_next(&m, &out) == -EPROTO);
    clock_response(7, -EAGAIN);
    CHECK(gb_clock_monitor_next(&m, &out) == -EPROTO);
    m.generation = UINT64_MAX;
    clock_response(-ECANCELED, -EAGAIN);
    CHECK(gb_clock_monitor_next(&m, &out) == -EOVERFLOW && !m.generation &&
          gb_clock_monitor_arm(&m, UINT64_MAX) == -EOVERFLOW);
    clock_close_error = EIO;
    CHECK(gb_clock_monitor_close(&m) == -EIO && !m.owner && m.fd == -1);
    CHECK(!gb_clock_monitor_close(&m));

    clock_scripted = false;
    clock_reset();
    CHECK(!gb_clock_monitor_open(&m) && (fcntl(m.fd, F_GETFD) & FD_CLOEXEC) &&
          (fcntl(m.fd, F_GETFL) & O_NONBLOCK));
    pthread_t thread;
    CHECK(!pthread_create(&thread, nullptr, foreign_clock_thread, &m) &&
          !pthread_join(thread, nullptr));
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    gb_source source;
    CHECK(!gb_reactor_source_duplicate(r, 17, m.fd, &source));
    struct gb_clock_observation start, end_obs;
    CHECK(!gb_clock_monitor_observe(&m, &start));
    uint64_t deadline = start.realtime + 5'000'000;
    CHECK(!gb_clock_monitor_arm(&m, deadline));
    gb_ticket ticket;
    CHECK(!gb_reactor_watch(r, 17, source, POLLIN, false, &m, &ticket));
    struct gb_io_event event;
    size_t count;
    uint64_t wait_end = test_deadline();
    do {
        CHECK(test_now() < wait_end && !gb_reactor_poll(r, &event, 1, wait_end, &count));
    } while (!count);
    CHECK(event.ticket == ticket && (event.result & POLLIN) && !gb_reactor_retire(r, 17, ticket));
    CHECK(gb_clock_monitor_next(&m, &end_obs) == 1 && end_obs.changes == GB_CLOCK_DEADLINE &&
          end_obs.realtime >= deadline && end_obs.generation == start.generation &&
          end_obs.boottime >= end_obs.monotonic_before);
    before = samples;
    CHECK(!gb_clock_monitor_next(&m, &end_obs) && samples == before);
    CHECK(!gb_clock_monitor_arm(&m, UINT64_MAX) && !gb_reactor_source_release(r, 17, source) &&
          !gb_clock_monitor_close(&m) && !gb_reactor_destroy(&r));
    clock_hooks_active = false;
}

/* ---- 4. Signal capture & stalled-writer retirement ----------------------- */

static void *existing_signal_thread(void *data)
{
    (void)data;
    while (!atomic_load(&signals_stop_thread)) {
        struct timespec delay = {.tv_nsec = 1'000'000};
        (void)nanosleep(&delay, nullptr);
    }
    return nullptr;
}

static void *release_signal_handler(void *data)
{
    int fd = *(int *)data;
    while (!atomic_load(&signals_closing))
        atomic_signal_fence(memory_order_seq_cst);
    struct timespec delay = {.tv_nsec = 15'000'000};
    CHECK(nanosleep(&delay, nullptr) == 0);
    CHECK(fcntl(fd, F_GETFD) >= 0);
    atomic_store(&signals_release_write, true);
    return nullptr;
}

static void test_signals(void)
{
    alarm(10);
    pthread_t old_thread;
    CHECK(pthread_create(&old_thread, nullptr, existing_signal_thread, nullptr) == 0);
    struct gb_signals signals = {}, other = {};
    CHECK(gb_signals_open(&signals) == 0 && gb_signals_open(&other) == -EBUSY);
    /* Write end of pipe is signals.fd + 1 or unknown; check pipe write fd via /proc or match !=
     * 1,2. */
    CHECK(pthread_kill(old_thread, SIGTERM) == 0);
    struct pollfd pollfd = {signals.fd, POLLIN, 0};
    CHECK(poll(&pollfd, 1, 2000) == 1);
    int signal;
    CHECK(gb_signals_read(&signals, &signal) == 1 && signal == SIGTERM);
    CHECK(gb_signals_read(&signals, &signal) == 0);
    atomic_store(&signals_target_fd, signals.fd);
    atomic_store(&signals_pause_write, true);
    CHECK(pthread_kill(old_thread, SIGINT) == 0);
    while (!atomic_load(&signals_entered))
        atomic_signal_fence(memory_order_seq_cst);
    pthread_t release;
    int fd = signals.fd;
    CHECK(pthread_create(&release, nullptr, release_signal_handler, &fd) == 0);
    atomic_store(&signals_closing, true);
    CHECK(gb_signals_close(&signals) == 0);
    CHECK(pthread_join(release, nullptr) == 0);
    atomic_store(&signals_pause_write, false);
    atomic_store(&signals_target_fd, -1);
    atomic_store(&signals_stop_thread, true);
    CHECK(pthread_join(old_thread, nullptr) == 0);
    CHECK(gb_signals_read(&signals, &signal) == -ESHUTDOWN && gb_signals_close(&signals) == 0);
    CHECK(gb_signals_open(&signals) == 0 && gb_signals_close(&signals) == 0);
    CHECK(!gb_signals_open_reload(&signals));
    CHECK(!raise(SIGHUP) && !raise(SIGHUP) && gb_signals_read(&signals, &signal) == 1 &&
          signal == SIGHUP && !gb_signals_read(&signals, &signal));
    CHECK(!raise(SIGHUP) && !raise(SIGTERM) && !raise(SIGHUP) &&
          gb_signals_read(&signals, &signal) == 1 && signal == SIGTERM &&
          !gb_signals_close(&signals));
    alarm(0);
}

/* ---- 5. Address space /proc/self/statm & RLIMIT_AS ----------------------- */

static void test_address_space(void)
{
    aspace_hooks_active = true;
    uint64_t out = 99;
    CHECK(!gb_address_space_current(&out) && out == 40960);
    aspace_chunk = 1;
    aspace_interrupted = true;
    CHECK(!gb_address_space_current(&out) && out == 40960);
    const char *invalid[] = {"", "1", "+1 ", "-1 ", " 1 ", "3x ", "18446744073709551616 "};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        aspace_before = invalid[i];
        out = 99;
        CHECK(gb_address_space_current(&out) < 0 && out == 99);
    }
    aspace_before = "18446744073709551615 ";
    CHECK(gb_address_space_current(&out) == -EOVERFLOW && out == 99);
    aspace_before = "10 1\n";
    aspace_page_size = 0;
    CHECK(gb_address_space_current(&out) == -EIO && out == 99);
    aspace_page_size = 4096;
    aspace_open_error = EACCES;
    CHECK(gb_address_space_current(&out) == -EACCES && out == 99);
    aspace_open_error = 0;
    aspace_read_error = EIO;
    CHECK(gb_address_space_current(&out) == -EIO && out == 99);
    aspace_read_error = 0;
    aspace_close_error = EINTR;
    unsigned previous = aspace_closes;
    CHECK(gb_address_space_current(&out) == -EINTR && out == 99 && aspace_closes == previous + 1);
    aspace_close_error = 0;
    CHECK(aspace_opens == aspace_closes + 1);

    struct gb_address_space_limit limit_out = {.initial_bytes = 1, .limit_bytes = 2};
    CHECK(gb_address_space_apply(0, &limit_out) == -EINVAL && limit_out.limit_bytes == 2);
    CHECK(gb_address_space_apply(UINT64_MAX, &limit_out) == -EINVAL && limit_out.limit_bytes == 2);
    CHECK(gb_address_space_apply(40959, &limit_out) == -ENOSPC && !aspace_writes &&
          limit_out.limit_bytes == 2);
    aspace_inherited = (struct rlimit){65536, 131072};
    CHECK(!gb_address_space_apply(100000, &limit_out) && limit_out.initial_bytes == 40960 &&
          limit_out.limit_bytes == 65536 && aspace_installed.rlim_cur == 65536 &&
          aspace_installed.rlim_max == 65536);
    aspace_set = false;
    aspace_after_text = "11 1\n";
    CHECK(!gb_address_space_apply(60000, &limit_out) && limit_out.limit_bytes == 57344);
    aspace_set = false;
    aspace_set_error = EPERM;
    limit_out.limit_bytes = 2;
    CHECK(gb_address_space_apply(60000, &limit_out) == -EPERM && limit_out.limit_bytes == 2);
    aspace_set_error = 0;
    aspace_fail_after = true;
    CHECK(gb_address_space_apply(60000, &limit_out) == -EIO && limit_out.limit_bytes == 2 &&
          aspace_set);
    aspace_fail_after = aspace_set = false;
    aspace_after_text = "20 1\n";
    CHECK(gb_address_space_apply(60000, &limit_out) == -ENOSPC && limit_out.limit_bytes == 2 &&
          aspace_set);
    aspace_set = false;
    aspace_get_error = EIO;
    CHECK(gb_address_space_apply(60000, &limit_out) == -EIO && limit_out.limit_bytes == 2);
    aspace_hooks_active = false;
}

static void test_wallpaper_reply(void)
{
    static const struct {
        size_t bytes;
        int status, expected;
    } cases[] = {
        {sizeof(int), 0, 0},          {sizeof(int), -ENODEV, -ENODEV}, {sizeof(int), -4095, -4095},
        {sizeof(int), 1, -EPIPE},     {sizeof(int), -4096, -EPIPE},    {sizeof(int) - 1, 0, -EPIPE},
        {2 * sizeof(int), 0, -EPIPE},
    };
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        int message[2] = {cases[i].status, 7};
        CHECK(send(pair[1], message, cases[i].bytes, MSG_NOSIGNAL) == (ssize_t)cases[i].bytes);
        CHECK(gb_wall_receive_status(pair[0]) == cases[i].expected);
    }
    CHECK(close(pair[1]) == 0 && gb_wall_receive_status(pair[0]) == -EPIPE);
    CHECK(close(pair[0]) == 0);
}
int main(void)
{
    test_wallpaper_reply();
    test_action_protocol();
    test_compute_scheduling();
    test_clock_and_frame_wire();
    test_epochs();
    test_clock_monitor();
    test_signals();
    test_address_space();
    puts("protocol_system_suite: wire codecs, compute pacing, epochs, clock monitor, signals & "
         "RLIMIT_AS passed");
}
