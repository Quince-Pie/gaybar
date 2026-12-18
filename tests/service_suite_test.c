#include "broker/block.h"
#include "broker/clock.h"
#include "broker/model_pacing_internal.h"
#include "broker/pacing.h"
#include "broker/provider.h"
#include "broker/service_internal.h"
#include "broker/stream_internal.h"
#include "module/buffer.h"
#include "net/dial_internal.h"
#include "net/lookup.h"
#include "net/service_internal.h"
#include "protocol/clock.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "support.h"
#include "system/clock.h"
#include "system/epoch.h"
#include "worker/wire.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbit.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

/* ========================================================================== *
 * Shared Linker Wrappers (--wrap)                                            *
 * ========================================================================== */

enum sv_wrap_mode {
    SV_WRAP_NONE = 0,
    SV_WRAP_SERVICE_LIFECYCLE,
    SV_WRAP_SERVICE_BUFFER,
    SV_WRAP_STREAM_FAULT,
    SV_WRAP_SERVICE_STREAM_FAULT,
    SV_WRAP_CLOCK_QUEUE,
    SV_WRAP_MODEL_PACING,
    SV_WRAP_FRAME_PLANS,
    SV_WRAP_DIAL_FAULT,
    SV_WRAP_RESOLVER_FAULT,
    SV_WRAP_LOOKUP,
};

static enum sv_wrap_mode g_sv_wrap_mode = SV_WRAP_NONE;

void *__real_malloc(size_t size);
void *__real_calloc(size_t n, size_t size);
void *__real_realloc(void *p, size_t size);
void __real_free(void *p);
int __real_clock_gettime(clockid_t clock, struct timespec *time);
int __real_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
void __real_freeaddrinfo(struct addrinfo *p);
int __real_gb_sys_monotonic(uint64_t *out);
int __real_gb_reactor_socket(struct gb_reactor *r, uint64_t owner, int domain, int type,
                             int protocol, void *context, gb_ticket *out);
int __real_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t time, void *context,
                         gb_ticket *out);
int __real_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out);
int __real_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd,
                                       gb_source *out);
int __real_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multishot, void *context, gb_ticket *out);
int __real_gb_reactor_connect(struct gb_reactor *r, uint64_t owner, gb_source source,
                              const struct sockaddr *address, uint32_t length, void *context,
                              gb_ticket *out);
int __real_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                         enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                         uint32_t flags, void *context, gb_ticket *out);
int __real_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out);
int __real_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket);
int __real_gb_reactor_source_release(struct gb_reactor *r, uint64_t owner, gb_source source);
int __real_gb_stream_start(struct gb_stream **out, struct gb_reactor *r, const struct sockaddr *a,
                           uint32_t bytes, const struct gb_stream_options *o);
int __real_gb_stream_prepare_receive(struct gb_stream *s, size_t bytes);
int __real_gb_stream_progress(struct gb_stream *s);
int __real_gb_stream_next(struct gb_stream *s, struct gb_stream_result *result);
int __real_gb_stream_status(const struct gb_stream *s, struct gb_stream_status *status);
int __real_gb_clock_queue_observe(struct gb_clock_queue *queue,
                                  struct gb_clock_observation *observation);
int __real_gb_buffer_reserve(struct gb_buffer *buffer, uint32_t length);
int __real_gb_worker_start_resolver(struct gb_worker **w, struct gb_reactor *r, uint64_t epoch,
                                    const char *path, const struct gb_preparer_limits *limits,
                                    uint64_t deadline);
int __real_gb_worker_progress(struct gb_worker *w);
int __real_gb_worker_next(struct gb_worker *w, struct gb_worker_notice *n);
int __real_gb_worker_abort(struct gb_worker *w, int error);
int __real_gb_worker_shutdown(struct gb_worker *w, uint64_t deadline);
int __real_gb_worker_destroy(struct gb_worker **w);
int __real_gb_worker_take_output(struct gb_worker *w, uint64_t sequence,
                                 struct gb_worker_output *out);

/* Fault states per sub-suite */
static unsigned sl_allocation, sl_fail_allocation, sl_cancel_attempts;
static bool sl_fail_cancel, sl_controlled_time;
static uint64_t sl_now_ns;

static bool sb_deny_allocation;
static unsigned sb_allocations, sb_growths;

enum stf_fault {
    STF_NONE,
    STF_ALLOCATE,
    STF_SOCKET,
    STF_DEADLINE,
    STF_ADOPT,
    STF_CONNECT,
    STF_SUBMIT,
    STF_CANCEL,
    STF_CLOCK,
    STF_CLOSE
};
static enum stf_fault stf_fault;
static bool stf_controlled_clock, stf_in_reactor_poll;
static uint64_t stf_now_ns;
static unsigned stf_cancels;

static unsigned ssf_allocation_count, ssf_failure;
static bool ssf_partial_start;

static unsigned cq_realtime_reads, cq_fail_watches, cq_fail_cancels;
static bool cq_fail_sample, cq_fail_allocate, cq_fail_duplicate;
static int cq_failed_fd;
static gb_ticket cq_last_watch, cq_last_cancel;
static uint64_t cq_fixed_realtime;

struct mp_alloc_entry {
    void *ptr;
    size_t bytes;
};
static struct mp_alloc_entry mp_live_table[512];
static size_t mp_live_bytes, mp_live_allocations, mp_fail_after;

static void mp_record_alloc(void *p, size_t bytes)
{
    for (size_t i = 0; i < sizeof(mp_live_table) / sizeof(mp_live_table[0]); ++i) {
        if (!mp_live_table[i].ptr) {
            mp_live_table[i] = (struct mp_alloc_entry){p, bytes};
            mp_live_bytes += bytes;
            ++mp_live_allocations;
            return;
        }
    }
    CHECK(false);
}

static unsigned fp_fail_allocation, fp_allocation_calls;
static unsigned fp_interrupted_samples;

static unsigned df_allocations, df_fail_at, df_preparations, df_fail_preparations;
static bool df_synthetic_schedule, df_synthetic_retire, df_enqueue_during_progress;
static struct gb_stream_status df_fake_status;
static void (*df_schedule_notification)(void *);
static void *df_schedule_context;

static struct gb_worker_notice rsf_notices[8];
static unsigned rsf_head, rsf_notice_count, rsf_aborts, rsf_stops;
static int rsf_start_error;
static bool rsf_partial_start, rsf_allocation_failure;
static uint8_t rsf_reply_bytes[GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES];

static struct addrinfo *lk_answers;
static const char *lk_expected_name;
static int lk_injected_error, lk_injected_errno;
static unsigned lk_called, lk_released, lk_allocations, lk_fail_allocation;

void *__wrap_malloc(size_t n);
void *__wrap_malloc(size_t n)
{
    switch (g_sv_wrap_mode) {
    case SV_WRAP_SERVICE_LIFECYCLE:
        return ++sl_allocation == sl_fail_allocation ? nullptr : __real_malloc(n);
    case SV_WRAP_SERVICE_BUFFER:
        ++sb_allocations;
        return sb_deny_allocation ? nullptr : __real_malloc(n);
    case SV_WRAP_STREAM_FAULT:
        return stf_fault == STF_ALLOCATE ? nullptr : __real_malloc(n);
    case SV_WRAP_SERVICE_STREAM_FAULT:
        return ++ssf_allocation_count == ssf_failure ? nullptr : __real_malloc(n);
    case SV_WRAP_MODEL_PACING: {
        if (mp_fail_after && !--mp_fail_after)
            return nullptr;
        void *p = __real_malloc(n ? n : 1);
        CHECK(p);
        mp_record_alloc(p, n);
        return p;
    }
    case SV_WRAP_FRAME_PLANS:
        ++fp_allocation_calls;
        if (fp_fail_allocation && !--fp_fail_allocation)
            return nullptr;
        return __real_malloc(n);
    case SV_WRAP_LOOKUP:
        return ++lk_allocations == lk_fail_allocation ? nullptr : __real_malloc(n);
    default:
        return __real_malloc(n);
    }
}

void *__wrap_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size)
{
    switch (g_sv_wrap_mode) {
    case SV_WRAP_SERVICE_LIFECYCLE:
        return ++sl_allocation == sl_fail_allocation ? nullptr : __real_calloc(count, size);
    case SV_WRAP_SERVICE_STREAM_FAULT:
        return ++ssf_allocation_count == ssf_failure ? nullptr : __real_calloc(count, size);
    case SV_WRAP_CLOCK_QUEUE:
        if (cq_fail_allocate) {
            cq_fail_allocate = false;
            return nullptr;
        }
        return __real_calloc(count, size);
    case SV_WRAP_MODEL_PACING: {
        CHECK(!size || count <= SIZE_MAX / size);
        if (mp_fail_after && !--mp_fail_after)
            return nullptr;
        size_t total = count * size;
        void *p = __real_calloc(count ? count : 1, size ? size : 1);
        CHECK(p);
        mp_record_alloc(p, total);
        return p;
    }
    case SV_WRAP_DIAL_FAULT:
        return ++df_allocations == df_fail_at ? nullptr : __real_calloc(count, size);
    case SV_WRAP_RESOLVER_FAULT:
        return rsf_allocation_failure ? nullptr : __real_calloc(count, size);
    default:
        return __real_calloc(count, size);
    }
}

void *__wrap_realloc(void *p, size_t n);
void *__wrap_realloc(void *p, size_t n)
{
    switch (g_sv_wrap_mode) {
    case SV_WRAP_SERVICE_LIFECYCLE:
        return ++sl_allocation == sl_fail_allocation ? nullptr : __real_realloc(p, n);
    case SV_WRAP_SERVICE_STREAM_FAULT:
        return ++ssf_allocation_count == ssf_failure ? nullptr : __real_realloc(p, n);
    default:
        return __real_realloc(p, n);
    }
}

void __wrap_free(void *p);
void __wrap_free(void *p)
{
    if (!p)
        return;
    if (g_sv_wrap_mode == SV_WRAP_MODEL_PACING) {
        bool found = false;
        for (size_t i = 0; i < sizeof(mp_live_table) / sizeof(mp_live_table[0]); ++i) {
            if (mp_live_table[i].ptr == p) {
                CHECK(mp_live_allocations && mp_live_bytes >= mp_live_table[i].bytes);
                mp_live_bytes -= mp_live_table[i].bytes;
                --mp_live_allocations;
                mp_live_table[i] = (struct mp_alloc_entry){};
                found = true;
                break;
            }
        }
        CHECK(found);
    }
    __real_free(p);
}

int __wrap_clock_gettime(clockid_t clock, struct timespec *time);
int __wrap_clock_gettime(clockid_t clock, struct timespec *time)
{
    if (g_sv_wrap_mode == SV_WRAP_CLOCK_QUEUE && clock == CLOCK_REALTIME) {
        ++cq_realtime_reads;
        if (cq_fail_sample) {
            cq_fail_sample = false;
            errno = EIO;
            return -1;
        }
        if (cq_fixed_realtime) {
            *time = (struct timespec){(time_t)(cq_fixed_realtime / 1'000'000'000),
                                      (long)(cq_fixed_realtime % 1'000'000'000)};
            return 0;
        }
    }
    return __real_clock_gettime(clock, time);
}

int __wrap_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
int __wrap_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result)
{
    if (g_sv_wrap_mode != SV_WRAP_LOOKUP)
        return __real_getaddrinfo(name, service, hints, result);
    ++lk_called;
    CHECK(!strcmp(name, lk_expected_name) && !strcmp(service, "6600"));
    CHECK(hints->ai_flags == (AI_NUMERICSERV | (strchr(name, ':') ? AI_NUMERICHOST : 0)) &&
          hints->ai_family == AF_UNSPEC && hints->ai_socktype == SOCK_STREAM &&
          hints->ai_protocol == IPPROTO_TCP);
    if (!lk_injected_error)
        *result = lk_answers;
    errno = lk_injected_errno;
    return lk_injected_error;
}

void __wrap_freeaddrinfo(struct addrinfo *p);
void __wrap_freeaddrinfo(struct addrinfo *p)
{
    if (g_sv_wrap_mode != SV_WRAP_LOOKUP) {
        __real_freeaddrinfo(p);
        return;
    }
    CHECK(p == lk_answers);
    ++lk_released;
}

int __wrap_gb_sys_monotonic(uint64_t *out);
int __wrap_gb_sys_monotonic(uint64_t *out)
{
    if (g_sv_wrap_mode == SV_WRAP_SERVICE_LIFECYCLE && sl_controlled_time) {
        *out = sl_now_ns;
        return 0;
    }
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && !stf_in_reactor_poll) {
        if (stf_fault == STF_CLOCK)
            return -EIO;
        if (stf_controlled_clock) {
            *out = stf_now_ns;
            return 0;
        }
    }
    return __real_gb_sys_monotonic(out);
}

int __wrap_gb_reactor_socket(struct gb_reactor *r, uint64_t owner, int domain, int type,
                             int protocol, void *context, gb_ticket *out);
int __wrap_gb_reactor_socket(struct gb_reactor *r, uint64_t owner, int domain, int type,
                             int protocol, void *context, gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && stf_fault == STF_SOCKET) {
        *out = 0;
        return -ENOMEM;
    }
    return __real_gb_reactor_socket(r, owner, domain, type, protocol, context, out);
}

int __wrap_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t time, void *context,
                         gb_ticket *out);
int __wrap_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t time, void *context,
                         gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && stf_fault == STF_DEADLINE) {
        *out = 0;
        return -ENOMEM;
    }
    return __real_gb_reactor_at(r, owner, time, context, out);
}

int __wrap_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out);
int __wrap_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out)
{
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && stf_fault == STF_ADOPT) {
        *out = 0;
        return -ENOMEM;
    }
    return __real_gb_reactor_source_adopt(r, owner, fd, out);
}

int __wrap_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd,
                                       gb_source *out);
int __wrap_gb_reactor_source_duplicate(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out)
{
    if (g_sv_wrap_mode == SV_WRAP_CLOCK_QUEUE && cq_fail_duplicate) {
        cq_fail_duplicate = false;
        cq_failed_fd = fd;
        return -EMFILE;
    }
    return __real_gb_reactor_source_duplicate(r, owner, fd, out);
}

int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multishot, void *context, gb_ticket *out);
int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multishot, void *context, gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_CLOCK_QUEUE) {
        if (cq_fail_watches) {
            --cq_fail_watches;
            return -ENOMEM;
        }
        int result = __real_gb_reactor_watch(r, owner, source, events, multishot, context, out);
        if (!result)
            cq_last_watch = *out;
        return result;
    }
    return __real_gb_reactor_watch(r, owner, source, events, multishot, context, out);
}

int __wrap_gb_reactor_connect(struct gb_reactor *r, uint64_t owner, gb_source source,
                              const struct sockaddr *address, uint32_t length, void *context,
                              gb_ticket *out);
int __wrap_gb_reactor_connect(struct gb_reactor *r, uint64_t owner, gb_source source,
                              const struct sockaddr *address, uint32_t length, void *context,
                              gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && stf_fault == STF_CONNECT) {
        *out = 0;
        return -ENOMEM;
    }
    return __real_gb_reactor_connect(r, owner, source, address, length, context, out);
}

int __wrap_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                         enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                         uint32_t flags, void *context, gb_ticket *out);
int __wrap_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                         enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                         uint32_t flags, void *context, gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && stf_fault == STF_SUBMIT) {
        *out = 0;
        return -ENOMEM;
    }
    return __real_gb_reactor_io(r, owner, source, kind, buffer, length, offset, flags, context,
                                out);
}

int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out);
int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out)
{
    if (g_sv_wrap_mode == SV_WRAP_SERVICE_LIFECYCLE) {
        ++sl_cancel_attempts;
        if (sl_fail_cancel) {
            *out = 0;
            return -ENOMEM;
        }
    } else if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT) {
        ++stf_cancels;
        if (stf_fault == STF_CANCEL) {
            *out = 0;
            return -ENOMEM;
        }
    } else if (g_sv_wrap_mode == SV_WRAP_CLOCK_QUEUE) {
        if (cq_fail_cancels) {
            --cq_fail_cancels;
            return -ENOMEM;
        }
        int result = __real_gb_reactor_cancel(r, owner, target, context, out);
        if (!result)
            cq_last_cancel = *out;
        return result;
    }
    return __real_gb_reactor_cancel(r, owner, target, context, out);
}

int __wrap_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket);
int __wrap_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket)
{
    if (g_sv_wrap_mode == SV_WRAP_DIAL_FAULT && df_synthetic_retire)
        return 0;
    return __real_gb_reactor_retire(r, owner, ticket);
}

int __wrap_gb_reactor_source_release(struct gb_reactor *r, uint64_t owner, gb_source source);
int __wrap_gb_reactor_source_release(struct gb_reactor *r, uint64_t owner, gb_source source)
{
    int result = __real_gb_reactor_source_release(r, owner, source);
    if (g_sv_wrap_mode == SV_WRAP_STREAM_FAULT && !result && stf_fault == STF_CLOSE)
        return -EINTR;
    return result;
}

int __wrap_gb_stream_start(struct gb_stream **out, struct gb_reactor *r, const struct sockaddr *a,
                           uint32_t bytes, const struct gb_stream_options *o);
int __wrap_gb_stream_start(struct gb_stream **out, struct gb_reactor *r, const struct sockaddr *a,
                           uint32_t bytes, const struct gb_stream_options *o)
{
    if (g_sv_wrap_mode == SV_WRAP_SERVICE_STREAM_FAULT) {
        unsigned saved_failure = ssf_failure;
        ssf_failure = 0;
        int result = __real_gb_stream_start(out, r, a, bytes, o);
        ssf_failure = saved_failure;
        return !result && ssf_partial_start ? -ENOMEM : result;
    }
    return __real_gb_stream_start(out, r, a, bytes, o);
}

int __wrap_gb_stream_prepare_receive(struct gb_stream *s, size_t bytes);
int __wrap_gb_stream_prepare_receive(struct gb_stream *s, size_t bytes)
{
    if (g_sv_wrap_mode == SV_WRAP_DIAL_FAULT) {
        ++df_preparations;
        if (df_fail_preparations) {
            --df_fail_preparations;
            return -ENOMEM;
        }
    }
    return __real_gb_stream_prepare_receive(s, bytes);
}

int __wrap_gb_stream_progress(struct gb_stream *s);
int __wrap_gb_stream_progress(struct gb_stream *s)
{
    if (g_sv_wrap_mode == SV_WRAP_DIAL_FAULT && df_synthetic_schedule) {
        if (df_enqueue_during_progress)
            df_schedule_notification(df_schedule_context);
        return 0;
    }
    return __real_gb_stream_progress(s);
}

int __wrap_gb_stream_next(struct gb_stream *s, struct gb_stream_result *result);
int __wrap_gb_stream_next(struct gb_stream *s, struct gb_stream_result *result)
{
    if (g_sv_wrap_mode == SV_WRAP_DIAL_FAULT && df_synthetic_schedule)
        return 0;
    return __real_gb_stream_next(s, result);
}

int __wrap_gb_stream_status(const struct gb_stream *s, struct gb_stream_status *status);
int __wrap_gb_stream_status(const struct gb_stream *s, struct gb_stream_status *status)
{
    if (g_sv_wrap_mode == SV_WRAP_DIAL_FAULT && df_synthetic_schedule) {
        *status = df_fake_status;
        return 0;
    }
    return __real_gb_stream_status(s, status);
}

int __wrap_gb_clock_queue_observe(struct gb_clock_queue *queue,
                                  struct gb_clock_observation *observation);
int __wrap_gb_clock_queue_observe(struct gb_clock_queue *queue,
                                  struct gb_clock_observation *observation)
{
    if (g_sv_wrap_mode == SV_WRAP_FRAME_PLANS && fp_interrupted_samples) {
        --fp_interrupted_samples;
        return -EINTR;
    }
    return __real_gb_clock_queue_observe(queue, observation);
}

int __wrap_gb_buffer_reserve(struct gb_buffer *buffer, uint32_t length);
int __wrap_gb_buffer_reserve(struct gb_buffer *buffer, uint32_t length)
{
    if (g_sv_wrap_mode == SV_WRAP_SERVICE_BUFFER) {
        ++sb_growths;
        return -ENOMEM;
    }
    return __real_gb_buffer_reserve(buffer, length);
}

int __wrap_gb_worker_start_resolver(struct gb_worker **w, struct gb_reactor *r, uint64_t epoch,
                                    const char *path, const struct gb_preparer_limits *limits,
                                    uint64_t deadline);
int __wrap_gb_worker_start_resolver(struct gb_worker **w, struct gb_reactor *r, uint64_t epoch,
                                    const char *path, const struct gb_preparer_limits *limits,
                                    uint64_t deadline)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_start_resolver(w, r, epoch, path, limits, deadline);
    CHECK(r && epoch && path && limits && deadline);
    *w = !rsf_start_error || rsf_partial_start ? (void *)rsf_notices : nullptr;
    return rsf_start_error;
}

int __wrap_gb_worker_progress(struct gb_worker *w);
int __wrap_gb_worker_progress(struct gb_worker *w)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_progress(w);
    CHECK(w);
    return 0;
}

int __wrap_gb_worker_next(struct gb_worker *w, struct gb_worker_notice *n);
int __wrap_gb_worker_next(struct gb_worker *w, struct gb_worker_notice *n)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_next(w, n);
    CHECK(w);
    if (rsf_head == rsf_notice_count)
        return 0;
    *n = rsf_notices[rsf_head++];
    return 1;
}

int __wrap_gb_worker_abort(struct gb_worker *w, int error);
int __wrap_gb_worker_abort(struct gb_worker *w, int error)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_abort(w, error);
    CHECK(w && error < 0);
    ++rsf_aborts;
    return 0;
}

int __wrap_gb_worker_shutdown(struct gb_worker *w, uint64_t deadline);
int __wrap_gb_worker_shutdown(struct gb_worker *w, uint64_t deadline)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_shutdown(w, deadline);
    CHECK(w && deadline);
    ++rsf_stops;
    return 0;
}

int __wrap_gb_worker_destroy(struct gb_worker **w);
int __wrap_gb_worker_destroy(struct gb_worker **w)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_destroy(w);
    CHECK(*w);
    *w = nullptr;
    return 0;
}

int __wrap_gb_worker_take_output(struct gb_worker *w, uint64_t sequence,
                                 struct gb_worker_output *out);
int __wrap_gb_worker_take_output(struct gb_worker *w, uint64_t sequence,
                                 struct gb_worker_output *out)
{
    if (g_sv_wrap_mode != SV_WRAP_RESOLVER_FAULT)
        return __real_gb_worker_take_output(w, sequence, out);
    CHECK(w && sequence == 9);
    uint8_t *copy = __real_malloc(sizeof(rsf_reply_bytes));
    CHECK(copy);
    memcpy(copy, rsf_reply_bytes, sizeof(rsf_reply_bytes));
    *out = (struct gb_worker_output){copy, sizeof(rsf_reply_bytes), sizeof(rsf_reply_bytes)};
    return 0;
}

static unsigned sv_descriptors(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    CHECK(closedir(d) == 0);
    return n;
}

/* ========================================================================== *
 * 1. service_test                                                            *
 * ========================================================================== */

static struct gb_service_result svc_await(struct gb_reactor *r, struct gb_services *s)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_service_result result;
        int ready = gb_services_next(s, &result);
        CHECK(ready >= 0);
        if (ready)
            return result;
        CHECK(gb_services_progress(s) == 0);
        struct gb_io_event events[32];
        size_t count;
        uint64_t wake;
        CHECK(gb_services_wait_deadline(s, end, &wake) == 0 &&
              gb_reactor_poll(r, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i) {
            struct gb_io_event wrong = events[i];
            ++wrong.owner;
            CHECK(gb_event_dispatch(&wrong) == -EPROTO);
            CHECK(gb_event_dispatch(&events[i]) == 0);
            CHECK(gb_event_dispatch(&events[i]) == -ESTALE);
        }
    }
}

static void run_service_basic(void)
{
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    CHECK(gb_services_create(&services, reactor) == 0);
    char path[] = "/tmp/gaybar-service-XXXXXX";
    int writer = mkstemp(path);
    CHECK(writer >= 0);
    uint32_t length = 70001;
    uint8_t *bytes = malloc(length);
    CHECK(bytes);
    for (uint32_t i = 0; i < length; ++i)
        bytes[i] = (uint8_t)i;
    CHECK(write(writer, bytes, length) == length);
    int reader = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(reader >= 0);
    gb_capability cap;
    CHECK(gb_services_grant_snapshot(services, 11, reader, length, 100, &cap) == 0);
    CHECK(gb_services_snapshot(services, 12, cap, 1) == -EPERM);
    CHECK(gb_services_snapshot(services, 11, cap, 1) == 0);
    CHECK(gb_services_snapshot(services, 11, cap, 2) == -EBUSY);
    struct gb_service_result result = svc_await(reactor, services);
    CHECK(!result.status && result.capability == cap && result.operation == 1 &&
          result.owner == 11 && result.source_id == 100);
    CHECK(result.bytes.length == length && !memcmp(result.bytes.data, bytes, length));
    CHECK(gb_services_ack(services, 12, cap, 1) == -EPERM);
    CHECK(gb_services_ack(services, 11, cap, 2) == -ESTALE);
    CHECK(gb_services_ack(services, 11, cap, 1) == 0);
    CHECK(gb_services_snapshot(services, 11, cap, 2) == -ESTALE);
    uint8_t extra = 0;
    CHECK(write(writer, &extra, 1) == 1);
    CHECK(gb_services_snapshot(services, 11, cap, 3) == 0);
    result = svc_await(reactor, services);
    CHECK(result.status == -EMSGSIZE && !result.bytes.length && !result.bytes.data);
    CHECK(gb_services_ack(services, 11, cap, 3) == 0);
    CHECK(ftruncate(writer, 0) == 0);
    CHECK(gb_services_snapshot(services, 11, cap, 4) == 0);
    result = svc_await(reactor, services);
    CHECK(!result.status && !result.bytes.length);
    CHECK(gb_services_ack(services, 11, cap, 4) == 0);
    CHECK(gb_services_snapshot(services, 11, cap, 5) == 0);
    CHECK(gb_services_cancel(services, 11, cap, 4) == -ESTALE);
    CHECK(gb_services_cancel(services, 11, cap, 5) == 0);
    result = svc_await(reactor, services);
    CHECK(result.status == -ECANCELED);
    CHECK(gb_services_revoke(services, 11, cap) == 0);
    CHECK(gb_services_ack(services, 11, cap, 5) == 0);
    CHECK(gb_services_snapshot(services, 11, cap, 6) == -ESTALE);
    reader = open(path, O_RDONLY | O_CLOEXEC);
    gb_capability replacement;
    CHECK(reader >= 0 &&
          gb_services_grant_snapshot(services, 11, reader, length, 101, &replacement) == 0);
    CHECK(replacement != cap && (uint32_t)replacement == (uint32_t)cap);
    CHECK(gb_services_cancel(services, 11, cap, 5) == -ESTALE);
    CHECK(gb_services_revoke(services, 11, replacement) == 0);

    gb_capability timers[130];
    for (unsigned i = 0; i < 130; ++i) {
        CHECK(gb_services_grant_timer(services, 20, 0, &timers[i]) == 0);
        CHECK(gb_services_timer(services, 20, timers[i], 1, UINT64_MAX) == 0);
    }
    CHECK(gb_services_revoke_owner(services, 20) == 0);
    for (unsigned i = 0; i < 130; ++i) {
        result = svc_await(reactor, services);
        CHECK(result.owner == 20 && result.kind == GB_CAP_TIMER && result.status == -ECANCELED);
        CHECK(gb_services_ack(services, 20, result.capability, 1) == 0);
    }
    CHECK(gb_services_grant_timer(services, 20, 0, &cap) == 0);
    CHECK(gb_services_snapshot(services, 20, cap, 1) == -EPERM);
    uint64_t due = test_now() + 1'000'000;
    CHECK(gb_services_timer(services, 20, cap, 1, due) == 0);
    result = svc_await(reactor, services);
    CHECK(!result.status && result.observed_ns >= due && !result.bytes.length);
    CHECK(gb_services_cancel(services, 20, cap, 1) == -ENOENT);
    CHECK(gb_services_ack(services, 20, cap, 1) == 0 && gb_services_revoke(services, 20, cap) == 0);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(services, &stats) == 0 && !stats.capabilities && !stats.operations &&
          !stats.ready);
    CHECK(gb_services_destroy(&services) == 0 && gb_reactor_destroy(&reactor) == 0);
    CHECK(close(writer) == 0 && unlink(path) == 0);
    free(bytes);
    puts("capability services: complete snapshots, exact quota, ownership, cancellation and growth "
         "passed");
}

/* ========================================================================== *
 * 2. service_owner_test                                                      *
 * ========================================================================== */

static struct gb_service_result so_await(struct gb_services *s, struct gb_reactor *r)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(gb_services_progress(s) == 0);
        struct gb_service_result result;
        int n = gb_services_next(s, &result);
        CHECK(n >= 0);
        if (n)
            return result;
        uint64_t wake;
        CHECK(gb_services_wait_deadline(s, end, &wake) == 0);
        struct gb_io_event events[8];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 8, wake, &count) == 0 && test_now() < end);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void so_drained_notice(void *owner)
{
    ++*(unsigned *)owner;
}

static void run_service_owner(void)
{
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_services *s;
    CHECK(gb_services_create(&s, r) == 0);
    struct gb_service_owner_lease old = {}, other = {};
    unsigned notices = 0;
    const struct gb_service_drain_watch watch = {so_drained_notice, &notices};
    bool active, drained, contains;
    CHECK(gb_services_owner_hold(s, 7, &old) == 0 &&
          gb_services_owner_state(&old, &active, &drained) == 0 && active && !drained &&
          gb_services_owner_hold(s, 7, &other) == -EBUSY && !other.group);
    CHECK(gb_services_destroy(&s) == -EBUSY);
    CHECK(gb_services_owner_watch_drain(&old, &watch) == -EINVAL);
    gb_capability a, b;
    CHECK(gb_services_grant_timer(s, 7, 0, &a) == 0 &&
          gb_services_timer(s, 7, a, 1, UINT64_MAX) == 0 && gb_services_owner_revoke(&old) == 0 &&
          gb_services_owner_state(&old, &active, &drained) == 0 && !active && !drained);
    CHECK(!gb_services_owner_watch_drain(&old, &watch) &&
          gb_services_owner_watch_drain(&old, &watch) == -EBUSY);
    CHECK(gb_services_grant_timer(s, 7, 0, &b) == 0 && gb_services_owner_hold(s, 7, &other) == 0 &&
          old.group != other.group && gb_services_owner_revoke(&old) == 0);
    CHECK(gb_services_owner_contains(&old, b, &contains) == 0 && !contains &&
          gb_services_owner_contains(&old, a, &contains) == 0 && contains);
    struct gb_service_result event = so_await(s, r);
    CHECK(event.capability == a && event.status == -ECANCELED && !notices);
    CHECK(gb_services_owner_state(&old, &active, &drained) == 0 && !active && !drained);
    CHECK(gb_services_ack(s, 7, a, 1) == 0 &&
          gb_services_owner_state(&old, &active, &drained) == 0 && !active && drained);
    CHECK(notices == 1 && gb_services_owner_watch_drain(&old, &watch) == 1 && notices == 1);
    CHECK(gb_services_owner_state(&other, &active, &drained) == 0 && active && !drained &&
          gb_services_timer(s, 7, b, 1, 0) == 0);
    event = so_await(s, r);
    CHECK(event.capability == b && !event.status && gb_services_ack(s, 7, b, 1) == 0);
    CHECK(gb_services_owner_release(&old) == 0 && !old.group && !old.services);
    CHECK(gb_services_owner_revoke(&other) == 0);
    do {
        CHECK(gb_services_progress(s) == 0 &&
              gb_services_owner_state(&other, &active, &drained) == 0);
    } while (!drained);
    CHECK(gb_services_owner_release(&other) == 0 && gb_services_destroy(&s) == 0 &&
          gb_reactor_destroy(&r) == 0);
    puts("owner leases: empty reservation, exclusive observer, exact old/new group authority, "
         "result acknowledgment and drain lifetime passed");
}

/* ========================================================================== *
 * 3. service_credit_test                                                     *
 * ========================================================================== */

static void scred_turn(struct gb_reactor *r, struct gb_services *s)
{
    CHECK(gb_services_progress(s) == 0);
    struct gb_io_event events[256];
    size_t count;
    CHECK(gb_reactor_poll(r, events, 256, 0, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void run_service_credit(void)
{
    enum { COUNT = 128 };
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&services, reactor) == 0);
    struct gb_service_owner_lease exclusive = {0}, observer = {0}, duplicate = {0};
    CHECK(gb_services_owner_hold(services, 1, &exclusive) == 0 &&
          gb_services_owner_borrow(services, 1, &observer) == 0 &&
          gb_services_owner_hold(services, 1, &duplicate) == -EBUSY);
    for (unsigned i = 0; i <= COUNT; ++i) {
        gb_capability timer;
        uint64_t owner = i == COUNT ? 2 : 1;
        CHECK(gb_services_grant_timer(services, owner, 0, &timer) == 0 &&
              gb_services_timer(services, owner, timer, 1, test_now()) == 0);
    }
    struct gb_service_result parked[COUNT];
    unsigned used = 0;
    bool other = false;
    uint64_t end = test_deadline();
    while (used != COUNT || !other) {
        scred_turn(reactor, services);
        CHECK(test_now() < end);
        struct gb_service_result result;
        int got;
        while ((got = gb_services_next(services, &result)) > 0) {
            if (result.owner == 1) {
                CHECK(used < COUNT);
                parked[used++] = result;
                CHECK(gb_services_defer(services, 1, result.capability, result.operation) == 0);
            } else {
                CHECK(result.owner == 2 && !other);
                other = true;
                CHECK(gb_services_ack(services, 2, result.capability, result.operation) == 0);
            }
        }
        CHECK(!got);
    }
    struct gb_service_stats stats;
    uint64_t deadline;
    CHECK(gb_services_stats(services, &stats) == 0 && stats.deferred == COUNT && !stats.ready &&
          gb_services_wait_deadline(services, UINT64_MAX, &deadline) == 0 &&
          deadline == UINT64_MAX);
    for (unsigned i = 0; i < 100; ++i) {
        struct gb_service_result result;
        CHECK(gb_services_progress(services) == 0 && gb_services_next(services, &result) == 0);
    }
    uint32_t resumed;
    bool pending;
    struct gb_service_result first, wrong;
    CHECK(gb_services_parked_head(&observer, &first) == 1 &&
          first.capability == parked[0].capability);
    CHECK(gb_services_claim_parked(&observer, &parked[1]) == -ESTALE);
    wrong = first;
    wrong.status = -EIO;
    CHECK(gb_services_claim_parked(&observer, &wrong) == -EPROTO &&
          !gb_services_claim_parked(&observer, &first) &&
          gb_services_claim_parked(&observer, &first) == -ESTALE);
    CHECK(gb_services_resume(&observer, 62, &resumed, &pending) == 0 && resumed == 62 && pending);
    unsigned reparked = 0;
    for (unsigned i = 0; i < 63; ++i) {
        struct gb_service_result result = first;
        if (i)
            CHECK(gb_services_next(services, &result) == 1);
        CHECK(result.capability == parked[i].capability &&
              gb_services_validate_result(services, &result) == 0);
        if (i % 5 == 0) {
            CHECK(gb_services_defer(services, 1, result.capability, 1) == 0);
            ++reparked;
        } else
            CHECK(gb_services_ack(services, 1, result.capability, 1) == 0);
    }
    CHECK(gb_services_stats(services, &stats) == 0 && stats.deferred == COUNT - 63 + reparked &&
          !stats.ready);
    CHECK(gb_services_owner_release(&exclusive) == 0 &&
          gb_services_owner_hold(services, 1, &exclusive) == 0 &&
          gb_services_owner_revoke(&exclusive) == 0);
    gb_capability replacement;
    CHECK(gb_services_grant_timer(services, 1, 0, &replacement) == 0);
    bool belongs, active, drained;
    CHECK(gb_services_owner_contains(&observer, replacement, &belongs) == 0 && !belongs);
    unsigned retired = 0;
    for (;;) {
        scred_turn(reactor, services);
        CHECK(test_now() < end);
        struct gb_service_result result;
        int got;
        while ((got = gb_services_next(services, &result)) > 0) {
            CHECK(result.owner == 1 && !result.status &&
                  gb_services_owner_contains(&observer, result.capability, &belongs) == 0 &&
                  belongs);
            CHECK(gb_services_ack(services, 1, result.capability, result.operation) == 0);
            ++retired;
        }
        CHECK(!got && gb_services_owner_state(&observer, &active, &drained) == 0 && !active);
        if (drained)
            break;
    }
    CHECK(retired == COUNT - 63 + reparked && gb_services_owner_release(&exclusive) == 0);
    struct gb_service_grant grant;
    CHECK(gb_services_describe(services, 1, replacement, &grant) == 0 && grant.active &&
          gb_services_owner_release(&observer) == 0);
    CHECK(gb_services_revoke_owner(services, 1) == 0 && gb_services_revoke_owner(services, 2) == 0);
    do {
        CHECK(gb_services_progress(services) == 0 && gb_services_stats(services, &stats) == 0);
    } while (stats.capabilities);
    CHECK(!stats.deferred && !stats.operations && gb_services_destroy(&services) == 0 &&
          gb_reactor_destroy(&reactor) == 0);
    puts("service credits: parked results do not spin, bounded FIFO resumption, independent "
         "owners, re-parking, exact group observers and revocation/regrant passed");
}

/* ========================================================================== *
 * 4. service_lifecycle_test                                                  *
 * ========================================================================== */

static void sl_tree_check(struct gb_services *s, uint32_t expected)
{
    struct frame {
        struct domain *node, *parent;
        uint64_t low, high;
        unsigned state, left_rank, right_rank;
        bool has_low, has_high;
    };
    struct frame *stack = __real_calloc((size_t)expected + 1, sizeof(*stack));
    CHECK(stack);
    uint32_t depth = 0, visited = 0, max_depth = 0;
    if (s->owners.rbh_root)
        stack[depth++].node = s->owners.rbh_root;
    while (depth) {
        if (depth > max_depth)
            max_depth = depth;
        CHECK(depth <= expected);
        struct frame *f = &stack[depth - 1];
        struct domain *d = f->node;
        if (!f->state) {
            CHECK(d->phase == DOMAIN_ACTIVE && d->live && d->id &&
                  (!f->has_low || d->id > f->low) && (!f->has_high || d->id < f->high));
            CHECK((struct domain *)((uintptr_t)d->tree.rbe_link[0] & ~(uintptr_t)3) == f->parent);
            f->state = 1;
            if (d->tree.rbe_link[1]) {
                stack[depth++] = (struct frame){.node = d->tree.rbe_link[1],
                                                .parent = d,
                                                .low = f->low,
                                                .has_low = f->has_low,
                                                .high = d->id,
                                                .has_high = true};
                continue;
            }
        }
        if (f->state == 1) {
            f->state = 2;
            if (d->tree.rbe_link[2]) {
                stack[depth++] = (struct frame){.node = d->tree.rbe_link[2],
                                                .parent = d,
                                                .low = d->id,
                                                .has_low = true,
                                                .high = f->high,
                                                .has_high = f->has_high};
                continue;
            }
        }
        uintptr_t bits = (uintptr_t)d->tree.rbe_link[0] & 3;
        unsigned rank = f->left_rank + (bits & 1 ? 2u : 1u);
        CHECK(rank == f->right_rank + (bits & 2 ? 2u : 1u));
        if (!d->tree.rbe_link[1] && !d->tree.rbe_link[2])
            CHECK(rank == 1);
        ++visited;
        --depth;
        if (depth) {
            f = &stack[depth - 1];
            if (f->state == 1)
                f->left_rank = rank;
            else
                f->right_rank = rank;
        }
    }
    CHECK(visited == expected && max_depth <= 2 * stdc_bit_width(expected));
    __real_free(stack);
}

static void sl_audit(struct gb_services *s)
{
    uint64_t live = 0, buffers = 0, pending = 0, owners = 0;
    uint32_t previous = GB_SERVICE_NONE;
    for (uint32_t i = s->cancel_head; i != GB_SERVICE_NONE; i = gb_services__at(s, i)->next) {
        struct capability *cap = gb_services__at(s, i);
        CHECK(++pending <= s->live && cap->previous == previous && (cap->flags & CANCEL_PENDING) &&
              cap->target && !cap->control && cap->phase == ACTIVE);
        previous = i;
    }
    CHECK(previous == s->cancel_tail && pending == s->pending_cancels);
    struct domain *prior = nullptr;
    for (struct domain *d = s->pending_owner_head; d; d = d->pending_next) {
        CHECK(++owners <= s->domains && d->pending_previous == prior &&
              d->phase == DOMAIN_REVOKING && d->head != GB_SERVICE_NONE);
        prior = d;
    }
    CHECK(prior == s->pending_owner_tail && owners == s->pending_owners);
    for (uint32_t i = 0; i < s->used; ++i) {
        struct capability *cap = gb_services__at(s, i);
        if (cap->phase == FREE || cap->phase == RETIRED)
            continue;
        ++live;
        CHECK(cap->domain && cap->domain->live);
        if (cap->kind == GB_CAP_SNAPSHOT)
            buffers += cap->file.buffer.limit;
        uint32_t members = 0, listed = 0, predecessor = GB_SERVICE_NONE;
        for (uint32_t at_index = cap->domain->head; at_index != GB_SERVICE_NONE;
             at_index = gb_services__at(s, at_index)->owner_next) {
            struct capability *member = gb_services__at(s, at_index);
            CHECK(++members <= cap->domain->live && member->domain == cap->domain &&
                  member->owner_previous == predecessor && !(member->flags & REVOKED));
            listed += at_index == i;
            predecessor = at_index;
        }
        CHECK(listed == !(cap->flags & REVOKED));
        if (cap->domain->phase == DOMAIN_ACTIVE)
            CHECK(gb_services__domain_find(s, cap->domain->id) == cap->domain);
        else
            CHECK(gb_services__domain_find(s, cap->domain->id) != cap->domain);
    }
    CHECK(live == s->live && buffers == s->buffer_bytes);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(s, &stats) == 0 && stats.capabilities == live &&
          stats.pending_cancels == pending && stats.pending_owners == owners);
}

static void sl_dispatch(struct gb_services *s, struct gb_reactor *r)
{
    uint64_t end;
    CHECK(gb_services_progress(s) == 0 && gb_services_wait_deadline(s, test_deadline(), &end) == 0);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void sl_drain(struct gb_services *s, struct gb_reactor *r)
{
    uint64_t end = test_deadline();
    while (s->live) {
        CHECK(test_now() < end);
        struct gb_service_result result;
        int n;
        while ((n = gb_services_next(s, &result)) > 0)
            CHECK(gb_services_ack(s, result.owner, result.capability, result.operation) == 0);
        CHECK(n == 0);
        CHECK(gb_services_progress(s) == 0);
        if (!s->live)
            break;
        sl_dispatch(s, r);
    }
    CHECK(!s->operations && !s->domains && !s->pending_owners && !s->pending_cancels);
    sl_audit(s);
}

static void sl_groups(struct gb_services *s, struct gb_reactor *r)
{
    gb_capability first[257], second[257], fresh;
    for (unsigned i = 0; i < 257; ++i)
        CHECK(gb_services_grant_timer(s, 7, 0, &first[i]) == 0 &&
              gb_services_grant_timer(s, 8, 0, &second[i]) == 0);
    struct domain *a = gb_services__domain_find(s, 7), *b = gb_services__domain_find(s, 8);
    CHECK(gb_services_revoke_owner(s, 7) == 0 && gb_services_revoke_owner(s, 8) == 0);
    struct gb_service_grant description;
    CHECK(gb_services_describe(s, 7, first[0], &description) == -ESHUTDOWN &&
          gb_services_timer(s, 7, first[0], 1, UINT64_MAX) == -ESHUTDOWN &&
          gb_services_timer(s, 8, first[0], 1, UINT64_MAX) == -EPERM);
    CHECK(gb_services_grant_timer(s, 7, 0, &fresh) == 0 && gb_services__domain_find(s, 7) != a &&
          gb_services_describe(s, 7, fresh, &description) == 0);
    sl_tree_check(s, 1);
    sl_audit(s);
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(gb_services_progress(s) == 0 && a->live == 256 - i && b->live == 257 - i);
        CHECK(gb_services_progress(s) == 0 && a->live == 256 - i && b->live == 256 - i);
    }
    CHECK(gb_services_progress(s) == 0 && gb_services_progress(s) == 0 && s->live == 1 &&
          s->domains == 1);
    CHECK(gb_services_describe(s, 7, fresh, &description) == 0 &&
          gb_services_describe(s, 7, first[0], &description) == -ESTALE);
    CHECK(gb_services_revoke_owner(s, 7) == 0);
    sl_drain(s, r);
}

static void sl_before_walk(struct gb_services *s, struct gb_reactor *r)
{
    gb_capability cap, next_cap;
    CHECK(gb_services_grant_timer(s, 9, 0, &cap) == 0 && gb_services_timer(s, 9, cap, 1, 0) == 0 &&
          gb_services_revoke_owner(s, 9) == 0);
    struct gb_io_event events[8];
    size_t count;
    CHECK(gb_reactor_poll(r, events, 8, test_deadline(), &count) == 0 && count == 1);
    struct gb_io_event stale = events[0];
    CHECK(gb_event_dispatch(&events[0]) == 0);
    struct gb_service_result result;
    CHECK(gb_services_next(s, &result) == 1 && result.status == -ECANCELED &&
          gb_services_ack(s, 9, cap, 1) == 0 && !s->live && !s->pending_owner_head);
    CHECK(gb_services_grant_timer(s, 9, 0, &next_cap) == 0 && (uint32_t)next_cap == (uint32_t)cap &&
          next_cap != cap && gb_services_timer(s, 9, next_cap, 1, UINT64_MAX) == 0);
    CHECK(gb_event_dispatch(&stale) == -ESTALE);
    CHECK(gb_services_revoke_owner(s, 9) == 0);
    sl_drain(s, r);
    CHECK(gb_services_grant_timer(s, 10, 0, &cap) == 0 && gb_services_timer(s, 10, cap, 1, 0) == 0);
    CHECK(gb_reactor_poll(r, events, 8, test_deadline(), &count) == 0 && count == 1 &&
          gb_event_dispatch(&events[0]) == 0 && gb_services_revoke_owner(s, 10) == 0);
    CHECK(gb_services_next(s, &result) == 1 && !result.status &&
          gb_services_ack(s, 10, cap, 1) == 0);
    CHECK(!s->live && !s->domains);
}

static void sl_pressure(struct gb_services *s, struct gb_reactor *r)
{
    gb_capability a, b, idle;
    CHECK(gb_services_grant_timer(s, 17, 0, &a) == 0 &&
          gb_services_grant_timer(s, 18, 0, &b) == 0 &&
          gb_services_timer(s, 17, a, 1, UINT64_MAX) == 0 &&
          gb_services_timer(s, 18, b, 1, UINT64_MAX) == 0);
    sl_controlled_time = sl_fail_cancel = true;
    sl_now_ns = 1'000'000'000;
    sl_cancel_attempts = 0;
    CHECK(gb_services_cancel(s, 17, a, 1) == 0 && sl_cancel_attempts == 1 &&
          gb_services_cancel(s, 18, b, 1) == 0 && sl_cancel_attempts == 1);
    uint64_t first_wake = s->retry_at, wake;
    CHECK(first_wake == sl_now_ns + 1'000'000 &&
          gb_services_wait_deadline(s, UINT64_MAX, &wake) == 0 && wake == first_wake);
    for (unsigned i = 0; i < 100; ++i)
        CHECK(gb_services_progress(s) == 0 && sl_cancel_attempts == 1);
    CHECK(gb_services_grant_timer(s, 19, 0, &idle) == 0 && gb_services_revoke_owner(s, 19) == 0 &&
          gb_services_wait_deadline(s, UINT64_MAX, &wake) == 0 && !wake &&
          gb_services_progress(s) == 0);
    CHECK(s->live == 2 && sl_cancel_attempts == 1);
    sl_audit(s);
    sl_now_ns = first_wake;
    CHECK(gb_services_progress(s) == 0 && sl_cancel_attempts == 2 &&
          s->retry_at == sl_now_ns + 2'000'000 && s->cancel_head == (uint32_t)b);
    sl_now_ns = s->retry_at;
    sl_fail_cancel = false;
    CHECK(gb_services_progress(s) == 0 && sl_cancel_attempts == 3 && s->pending_cancels == 1 &&
          !s->retry_at);
    CHECK(gb_services_progress(s) == 0 && sl_cancel_attempts == 4 && !s->pending_cancels);
    sl_controlled_time = false;
    CHECK(gb_services_revoke_owner(s, 17) == 0 && gb_services_revoke_owner(s, 18) == 0);
    sl_drain(s, r);
}

static int sl_reader_for(const char *bytes, size_t length)
{
    char path[] = "/tmp/gaybar-owner-snapshot-XXXXXX";
    int writer = mkstemp(path);
    CHECK(writer >= 0 && write(writer, bytes, length) == (ssize_t)length);
    int reader = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(reader >= 0 && close(writer) == 0 && unlink(path) == 0);
    return reader;
}

static struct gb_service_result sl_result_for(struct gb_services *s, struct gb_reactor *r)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_service_result result;
        int n = gb_services_next(s, &result);
        CHECK(n >= 0 && test_now() < end);
        if (n)
            return result;
        sl_dispatch(s, r);
    }
}

static void sl_loans(struct gb_services *s, struct gb_reactor *r)
{
    gb_capability old, fresh;
    CHECK(gb_services_grant_snapshot(s, 41, sl_reader_for("old!", 4), 4096, 71, &old) == 0 &&
          gb_services_snapshot(s, 41, old, 1) == 0);
    struct gb_service_result retained = sl_result_for(s, r);
    CHECK(!retained.status && retained.source_id == 71 && retained.bytes.length == 4);
    CHECK(gb_services_revoke_owner(s, 41) == 0 &&
          gb_services_grant_snapshot(s, 41, sl_reader_for("new?", 4), 4096, 72, &fresh) == 0 &&
          gb_services_snapshot(s, 41, fresh, 1) == 0);
    struct gb_service_result next = sl_result_for(s, r);
    CHECK(!next.status && next.capability == fresh && next.source_id == 72 &&
          !memcmp(next.bytes.data, "new?", 4) && !memcmp(retained.bytes.data, "old!", 4));
    CHECK(s->domains == 2 && s->live == 2);
    sl_audit(s);
    CHECK(gb_services_ack(s, 41, old, 1) == 0 && s->domains == 1 &&
          !memcmp(next.bytes.data, "new?", 4) && gb_services_ack(s, 41, fresh, 1) == 0 &&
          gb_services_revoke_owner(s, 41) == 0);
    sl_drain(s, r);
}

static void sl_probe_during_retry(struct gb_services *s, struct gb_reactor *r)
{
    gb_capability a, b, snapshot;
    CHECK(gb_services_grant_timer(s, 51, 0, &a) == 0 &&
          gb_services_grant_timer(s, 52, 0, &b) == 0 &&
          gb_services_timer(s, 51, a, 1, UINT64_MAX) == 0 &&
          gb_services_timer(s, 52, b, 1, UINT64_MAX) == 0 &&
          gb_services_grant_snapshot(s, 53, sl_reader_for("xy", 2), 1, 91, &snapshot) == 0 &&
          gb_services_snapshot(s, 53, snapshot, 1) == 0);
    struct gb_io_event event;
    size_t count;
    CHECK(gb_reactor_poll(r, &event, 1, test_deadline(), &count) == 0 && count == 1 &&
          event.result == 1 && gb_event_dispatch(&event) == 0);
    struct capability *cap;
    CHECK(gb_services__lookup(s, 53, snapshot, &cap) == 0 && cap->target &&
          cap->file.buffer.length == 1);
    sl_controlled_time = sl_fail_cancel = true;
    sl_now_ns = 1'000'000'000;
    CHECK(gb_services_cancel(s, 51, a, 1) == 0 && gb_services_cancel(s, 53, snapshot, 1) == 0 &&
          gb_services_cancel(s, 52, b, 1) == 0 && s->pending_cancels == 3);
    CHECK(cap->previous == (uint32_t)a && cap->next == (uint32_t)b);
    CHECK(gb_reactor_poll(r, &event, 1, test_deadline(), &count) == 0 && count == 1 &&
          event.result == 1 && gb_event_dispatch(&event) == 0);
    struct gb_service_result result;
    CHECK(gb_services_next(s, &result) == 1 && result.capability == snapshot &&
          result.status == -ECANCELED && s->pending_cancels == 2 &&
          gb_services__at(s, (uint32_t)a)->next == (uint32_t)b &&
          gb_services__at(s, (uint32_t)b)->previous == (uint32_t)a);
    CHECK(gb_services_revoke(s, 53, snapshot) == 0 && gb_services_ack(s, 53, snapshot, 1) == 0);
    sl_audit(s);
    sl_controlled_time = sl_fail_cancel = false;
    CHECK(gb_services_revoke_owner(s, 51) == 0 && gb_services_revoke_owner(s, 52) == 0);
    sl_drain(s, r);
}

static uint64_t sl_random_word(uint64_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static void sl_trees(struct gb_services *s, struct gb_reactor *r)
{
    enum { COUNT = 1024 };
    uint64_t ids[COUNT], random = 0x49170;
    gb_capability caps[COUNT];
    for (unsigned pattern = 0; pattern < 4; ++pattern) {
        for (unsigned i = 0; i < COUNT; ++i) {
            ids[i] = pattern == 0   ? i + 1
                     : pattern == 1 ? UINT64_MAX - i
                     : pattern == 2 ? ((uint64_t)i << 32) | 17
                                    : sl_random_word(&random);
            CHECK(gb_services_grant_timer(s, ids[i], 0, &caps[i]) == 0);
            sl_tree_check(s, i + 1);
        }
        for (unsigned remaining = COUNT; remaining; --remaining) {
            unsigned at_index = (unsigned)(sl_random_word(&random) % remaining);
            uint64_t id = ids[at_index];
            gb_capability cap = caps[at_index];
            ids[at_index] = ids[remaining - 1];
            caps[at_index] = caps[remaining - 1];
            CHECK(gb_services_revoke_owner(s, id) == 0);
            sl_tree_check(s, remaining - 1);
            struct gb_service_grant info;
            CHECK(gb_services_describe(s, id, cap, &info) == -ESHUTDOWN &&
                  gb_services_progress(s) == 0);
            for (unsigned i = 0; i < remaining - 1; ++i)
                CHECK(gb_services_describe(s, ids[i], caps[i], &info) == 0);
        }
        sl_drain(s, r);
    }
}

static void sl_allocations(struct gb_reactor *r)
{
    char path[] = "/tmp/gaybar-owner-allocation-XXXXXX";
    int writer = mkstemp(path);
    CHECK(writer >= 0 && write(writer, "x", 1) == 1);
    unsigned failures = 0;
    for (unsigned failure = 1; failure < 10; ++failure) {
        struct gb_services *s;
        CHECK(gb_services_create(&s, r) == 0);
        int reader = open(path, O_RDONLY | O_CLOEXEC);
        CHECK(reader >= 0);
        sl_allocation = 0;
        sl_fail_allocation = failure;
        gb_capability cap;
        int result = gb_services_grant_snapshot(s, 39, reader, 1024, 17, &cap);
        sl_fail_allocation = 0;
        if (!result) {
            CHECK(gb_services_revoke(s, 39, cap) == 0 && gb_services_destroy(&s) == 0);
            break;
        }
        CHECK(result == -ENOMEM && !cap && fcntl(reader, F_GETFD) >= 0 && close(reader) == 0 &&
              !s->live && !s->domains && !s->buffer_bytes && RB_EMPTY(&s->owners));
        ++failures;
        sl_audit(s);
        CHECK(gb_services_destroy(&s) == 0);
    }
    CHECK(failures == 4 && close(writer) == 0 && unlink(path) == 0);
}

static void run_service_lifecycle(void)
{
    sl_allocation = sl_fail_allocation = sl_cancel_attempts = 0;
    sl_fail_cancel = sl_controlled_time = false;
    g_sv_wrap_mode = SV_WRAP_SERVICE_LIFECYCLE;
    gb_services_set_turn_steps_for_test(1);

    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_services *s;
    CHECK(gb_services_create(&s, r) == 0);
    sl_groups(s, r);
    sl_before_walk(s, r);
    sl_pressure(s, r);
    sl_loans(s, r);
    sl_probe_during_retry(s, r);
    sl_trees(s, r);
    CHECK(gb_services_destroy(&s) == 0);
    sl_allocations(r);
    CHECK(gb_reactor_destroy(&r) == 0);

    gb_services_set_turn_steps_for_test(0);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("service lifecycle: immediate group revocation, same-owner regrant, fair bounded "
         "retirement, completion-before-walk, stale callbacks, pressure deadlines, independent "
         "rank checks and allocation unwind passed");
}

/* ========================================================================== *
 * 5. service_buffer_test                                                     *
 * ========================================================================== */

static struct gb_service_result sb_await(struct gb_services *services, struct gb_reactor *r)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_service_result result;
        int n = gb_services_next(services, &result);
        CHECK(n >= 0);
        if (n)
            return result;
        CHECK(test_now() < end && gb_services_progress(services) == 0);
        struct gb_io_event events[16];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 16, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void run_service_buffer(void)
{
    sb_deny_allocation = false;
    sb_allocations = sb_growths = 0;
    g_sv_wrap_mode = SV_WRAP_SERVICE_BUFFER;

    struct gb_reactor *r;
    struct gb_services *s;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0 && gb_services_create(&s, r) == 0);
    gb_capability timer;
    CHECK(gb_services_grant_timer(s, 1, 0, &timer) == 0 && gb_services_revoke(s, 1, timer) == 0);
    char path[] = "/tmp/gaybar-snapshot-reserve-XXXXXX";
    int writer = mkstemp(path), reader = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(writer >= 0 && reader >= 0);
    constexpr uint32_t quota = 1024 * 1024;
    gb_capability cap = 123;
    sb_deny_allocation = true;
    CHECK(gb_services_grant_snapshot(s, 1, reader, quota, 7, &cap) == -ENOMEM && !cap &&
          fcntl(reader, F_GETFD) >= 0);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(s, &stats) == 0 && !stats.capabilities && !stats.operations);
    sb_deny_allocation = false;
    CHECK(gb_services_grant_snapshot(s, 1, reader, quota, 7, &cap) == 0);
    struct capability *native;
    CHECK(gb_services__lookup(s, 1, cap, &native) == 0 && s->buffer_bytes == quota &&
          native->file.buffer.limit == quota && native->file.buffer.data);
    uint8_t *base = native->file.buffer.data;
    unsigned admitted_allocations = sb_allocations;
    uint8_t *bytes = __real_malloc(quota + 1);
    CHECK(bytes);
    for (uint32_t i = 0; i <= quota; ++i)
        bytes[i] = (uint8_t)(i * 19u + i / 1024);
    const uint32_t lengths[] = {0, 1, 16384, 16385, 70001, quota, quota + 1, 7};
    sb_deny_allocation = true;
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        CHECK(ftruncate(writer, 0) == 0 && pwrite(writer, bytes, lengths[i], 0) == lengths[i]);
        CHECK(gb_services_snapshot(s, 1, cap, i + 1) == 0);
        struct gb_service_result result = sb_await(s, r);
        CHECK(result.operation == i + 1 && native->file.buffer.data == base &&
              native->file.buffer.limit == quota && sb_allocations == admitted_allocations &&
              !sb_growths);
        if (lengths[i] > quota)
            CHECK(result.status == -EMSGSIZE && !result.bytes.length && !result.bytes.data);
        else
            CHECK(!result.status && result.bytes.length == lengths[i] &&
                  !memcmp(result.bytes.data, bytes, lengths[i]));
        CHECK(gb_services_ack(s, 1, cap, i + 1) == 0);
    }
    sb_deny_allocation = false;
    CHECK(gb_services_revoke(s, 1, cap) == 0 && gb_services_destroy(&s) == 0 &&
          gb_reactor_destroy(&r) == 0 && close(writer) == 0 && unlink(path) == 0);
    __real_free(bytes);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("snapshot reservation: admission failure preserves caller FD, stable contiguous extent, "
         "no allocation/growth during reads, exact quota probe and shrink/reuse passed");
}

/* ========================================================================== *
 * 6. block_service_test                                                      *
 * ========================================================================== */

static struct gb_services *blk_services;
static struct gb_reactor *blk_reactor;

static void blk_notified(void *owner)
{
    ++*(unsigned *)owner;
}

static struct gb_service_result blk_await_result(gb_capability cap, uint64_t operation, int status)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_service_result result;
        CHECK(!gb_services_progress(blk_services));
        int have = gb_services_next(blk_services, &result);
        CHECK(have >= 0);
        if (have) {
            CHECK(result.capability == cap && result.operation == operation &&
                  result.status == status && !gb_services_validate_result(blk_services, &result));
            if (status)
                CHECK(!result.bytes.length);
            return result;
        }
        uint64_t wake;
        CHECK(test_now() < end && !gb_services_wait_deadline(blk_services, end, &wake));
        struct gb_io_event events[8];
        size_t count;
        CHECK(!gb_reactor_poll(blk_reactor, events, 8, wake, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static void blk_disk_handoff(void)
{
    char path[] = "/tmp/gaybar-disk-order-XXXXXX";
    int fd = mkstemp(path), witness = open(path, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0 && witness >= 0 && !unlink(path) && !ftruncate(fd, 4096) &&
          !flock(fd, LOCK_EX | LOCK_NB));
    const struct gb_block_info info = {4096, 512, true}, resized = {8192, 512, true};
    unsigned notifications[2] = {};
    const struct gb_service_drain_watch watches[] = {{blk_notified, &notifications[0]},
                                                     {blk_notified, &notifications[1]}};
    gb_capability a, b, c, denied;
    CHECK(!gb_services_grant_prepared_block(blk_services, 10, fd, &info, 100, &a));
    const uint8_t first = 'A', last = 'C';
    struct gb_block_request write = {a, 0, 1, GB_BLOCK_WRITE, GB_BLOCK_FUA, {&first, 1}};
    CHECK(!gb_services_block_prepare(blk_services, 10, 1, &write) &&
          !gb_services_block_part(blk_services, 10, a, 1, write.bytes));
    struct gb_io_event held;
    size_t n;
    CHECK(!gb_reactor_poll(blk_reactor, &held, 1, test_deadline(), &n) && n == 1 &&
          held.owner == 10 && held.result == 1);
    CHECK(gb_services_queue_block(blk_services, 11, 18, a, &info, 101, &watches[0], &denied) ==
              -EPERM &&
          gb_services_queue_block(blk_services, 11, 10, a, &resized, 101, &watches[0], &denied) ==
              -ESTALE &&
          !gb_services_queue_block(blk_services, 11, 10, a, &info, 101, &watches[0], &b) &&
          gb_services_queue_block(blk_services, 12, 10, a, &info, 102, &watches[1], &denied) ==
              -EBUSY &&
          !gb_services_queue_block(blk_services, 12, 11, b, &info, 102, &watches[1], &c));
    write.capability = b;
    CHECK(gb_services_block_prepare(blk_services, 11, 1, &write) == -EAGAIN &&
          !gb_services_revoke(blk_services, 11, b));
    write.capability = c;
    write.bytes = (struct gb_bytes){&last, 1};
    CHECK(!notifications[0] && !notifications[1] &&
          gb_services_block_prepare(blk_services, 12, 1, &write) == -EAGAIN &&
          !gb_services_revoke(blk_services, 10, a) && !gb_event_dispatch(&held));
    (void)blk_await_result(a, 1, -ECANCELED);
    uint8_t observed;
    CHECK(gb_services_block_prepare(blk_services, 12, 1, &write) == -EAGAIN &&
          pread(witness, &observed, 1, 0) == 1 && observed == first &&
          flock(witness, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK &&
          !gb_services_ack(blk_services, 10, a, 1) && !notifications[0] && notifications[1] == 1 &&
          flock(witness, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK &&
          !gb_services_block_prepare(blk_services, 12, 1, &write) &&
          !gb_services_block_part(blk_services, 12, c, 1, write.bytes));
    (void)blk_await_result(c, 1, 0);
    CHECK(!gb_services_ack(blk_services, 12, c, 1) &&
          gb_services_queue_block(blk_services, 13, 10, a, &info, 103, &watches[0], &denied) ==
              -ESTALE &&
          pread(witness, &observed, 1, 0) == 1 && observed == last &&
          !gb_services_revoke(blk_services, 12, c) && !flock(witness, LOCK_EX | LOCK_NB) &&
          !close(witness));
    puts("block handoff: held write completion and ACK, cancelled middle owner, continuous "
         "exclusive lock and final successor write passed");
}

static int blk_space_recovery(const char *path)
{
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&blk_reactor, &config, &diagnostic) &&
          !gb_services_create(&blk_services, blk_reactor));
    struct statfs fs;
    CHECK(!statfs(path, &fs) && fs.f_type == TMPFS_MAGIC && fs.f_bsize > 0 &&
          fs.f_blocks <= (128u << 10) / (unsigned long)fs.f_bsize);
    char *file;
    CHECK(asprintf(&file, "%s/volume-XXXXXX", path) > 0);
    int fd = mkstemp(file);
    CHECK(fd >= 0 && !unlink(file) && !flock(fd, LOCK_EX | LOCK_NB) && !ftruncate(fd, 1 << 20));
    free(file);
    const struct gb_block_info info = {1 << 20, 4096, true};
    gb_capability cap;
    CHECK(!gb_services_grant_prepared_block(blk_services, 1, fd, &info, 1, &cap));
    uint8_t bytes[4096];
    memset(bytes, 0x73, sizeof(bytes));
    struct gb_block_request write = {
        cap, 0, sizeof(bytes), GB_BLOCK_WRITE, GB_BLOCK_FUA, {bytes, sizeof(bytes)}};
    uint64_t op = 0;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(write.offset <= (128u << 10) &&
              !gb_services_block_prepare(blk_services, 1, ++op, &write) &&
              !gb_services_block_part(blk_services, 1, cap, op, write.bytes));
        struct gb_service_result result;
        int next;
        while (!(next = gb_services_next(blk_services, &result))) {
            struct gb_io_event e;
            size_t count;
            CHECK(test_now() < end && !gb_reactor_poll(blk_reactor, &e, 1, end, &count));
            if (count)
                CHECK(!gb_event_dispatch(&e));
        }
        CHECK(next == 1 && result.capability == cap && result.operation == op &&
              !result.bytes.length && !gb_services_ack(blk_services, 1, cap, op));
        if (result.status) {
            CHECK(result.status == -ENOSPC && write.offset >= 2 * sizeof(bytes));
            break;
        }
        write.offset += sizeof(bytes);
    }
    struct gb_block_request read = {cap, sizeof(bytes), sizeof(bytes), GB_BLOCK_READ, 0, {}};
    CHECK(!gb_services_block_prepare(blk_services, 1, ++op, &read));
    struct gb_service_result result = blk_await_result(cap, op, 0);
    CHECK(result.bytes.length == sizeof(bytes) &&
          !memcmp(result.bytes.data, bytes, sizeof(bytes)) &&
          !gb_services_ack(blk_services, 1, cap, op));
    struct gb_block_request discard = {cap, 0, sizeof(bytes), GB_BLOCK_DISCARD, 0, {}};
    CHECK(!gb_services_block_prepare(blk_services, 1, ++op, &discard));
    (void)blk_await_result(cap, op, 0);
    CHECK(!gb_services_ack(blk_services, 1, cap, op) &&
          !gb_services_block_prepare(blk_services, 1, ++op, &write) &&
          !gb_services_block_part(blk_services, 1, cap, op, write.bytes));
    (void)blk_await_result(cap, op, 0);
    CHECK(!gb_services_ack(blk_services, 1, cap, op));
    read.offset = write.offset;
    CHECK(!gb_services_block_prepare(blk_services, 1, ++op, &read));
    result = blk_await_result(cap, op, 0);
    CHECK(result.bytes.length == sizeof(bytes) &&
          !memcmp(result.bytes.data, bytes, sizeof(bytes)) &&
          !gb_services_ack(blk_services, 1, cap, op) && !gb_services_revoke(blk_services, 1, cap) &&
          !gb_services_destroy(&blk_services) && !gb_reactor_destroy(&blk_reactor));
    puts("block service: real backing ENOSPC, neighboring data, discard and same-grant write "
         "recovery passed");
    return 0;
}

static void run_block_service(void)
{
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&blk_reactor, &config, &diagnostic) &&
          !gb_services_create(&blk_services, blk_reactor));
    blk_disk_handoff();
    char path[] = "/tmp/gaybar-block-lifetime-XXXXXX";
    int fd = mkstemp(path), witness = open(path, O_RDWR | O_CLOEXEC);
    uint64_t base = UINT64_C(1) << 32;
    struct gb_block_info info = {base + 4096, 1024, true};
    CHECK(fd >= 0 && witness >= 0 && !flock(fd, LOCK_EX | LOCK_NB) &&
          !ftruncate(fd, (off_t)info.capacity));
    struct gb_service_owner_lease old = {};
    CHECK(!gb_services_owner_hold(blk_services, 1, &old));
    gb_capability cap, timer;
    CHECK(!gb_services_grant_prepared_block(blk_services, 1, fd, &info, 100, &cap) &&
          !gb_services_grant_timer(blk_services, 2, 0, &timer));
    struct gb_service_grant grant;
    CHECK(!gb_services_describe(blk_services, 1, cap, &grant) && grant.kind == GB_CAP_BLOCK &&
          grant.source == 100 && grant.limit == 1024 && grant.result_limit == 1024);
    uint8_t original[1024], verify[1024];
    memset(original, 0xa7, sizeof(original));
    struct gb_block_request write = {
        cap, 1024, 1024, GB_BLOCK_WRITE, GB_BLOCK_FUA, {original, sizeof(original)}};
    CHECK(gb_services_block_prepare(blk_services, 2, 1, &write) == -EPERM &&
          !gb_services_block_prepare(blk_services, 1, 1, &write) &&
          !gb_services_block_part(blk_services, 1, cap, 1, (struct gb_bytes){original, 733}) &&
          gb_services_block_part(blk_services, 1, cap, 2, write.bytes) == -ESTALE &&
          gb_services_block_part(blk_services, 2, cap, 1, write.bytes) == -EPERM &&
          gb_services_block_part(blk_services, 1, cap, 1, write.bytes) == -EINVAL);
    CHECK(!gb_services_timer(blk_services, 2, timer, 1, test_now()));
    (void)blk_await_result(timer, 1, 0);
    CHECK(!gb_services_ack(blk_services, 2, timer, 1) &&
          !gb_services_cancel(blk_services, 1, cap, 1));
    (void)blk_await_result(cap, 1, -ECANCELED);
    CHECK(!gb_services_ack(blk_services, 1, cap, 1) &&
          pread(witness, verify, sizeof(verify), 1024) == sizeof(verify));
    for (size_t i = 0; i < sizeof(verify); ++i)
        CHECK(!verify[i]);
    CHECK(!gb_services_block_prepare(blk_services, 1, 2, &write) &&
          !gb_services_block_part(blk_services, 1, cap, 2, write.bytes));
    memset(original, 0, sizeof(original));
    CHECK(gb_services_block_part(blk_services, 1, cap, 2, write.bytes) == -EINVAL);
    CHECK(!blk_await_result(cap, 2, 0).bytes.length && !gb_services_ack(blk_services, 1, cap, 2));
    CHECK(pread(witness, verify, sizeof(verify), 1024) == sizeof(verify));
    for (size_t i = 0; i < sizeof(verify); ++i)
        CHECK(verify[i] == 0xa7);
    CHECK(pwrite(witness, "L", 1, 511) == 1 && pwrite(witness, "R", 1, (off_t)base + 1024) == 1);
    struct gb_block_request discard = {cap, 512, base + 512, GB_BLOCK_DISCARD, 0, {}};
    CHECK(!gb_services_block_prepare(blk_services, 1, 3, &discard) &&
          !blk_await_result(cap, 3, 0).bytes.length && !gb_services_ack(blk_services, 1, cap, 3) &&
          pread(witness, verify, 2, 511) == 2 && verify[0] == 'L' && !verify[1] &&
          pread(witness, verify, 2, (off_t)base + 1023) == 2 && !verify[0] && verify[1] == 'R');
    struct gb_block_request read = {cap, 1024, 256, GB_BLOCK_READ, 0, {}};
    CHECK(!ftruncate(witness, 1100) && !gb_services_block_prepare(blk_services, 1, 4, &read));
    (void)blk_await_result(cap, 4, -EIO);
    CHECK(!gb_services_ack(blk_services, 1, cap, 4) && !ftruncate(witness, (off_t)info.capacity));
    read.offset = UINT64_MAX - 7;
    CHECK(gb_services_block_prepare(blk_services, 1, 5, &read) == -ERANGE);
    read.offset = 0;
    CHECK(gb_services_block_prepare(blk_services, 1, 5, &read) == -ESTALE &&
          !gb_services_block_prepare(blk_services, 1, 6, &read) &&
          gb_reactor_flush(blk_reactor) >= 0 && !gb_services_owner_revoke(&old));
    gb_capability other;
    CHECK(!gb_services_grant_timer(blk_services, 1, 0, &other));
    (void)blk_await_result(cap, 6, -ECANCELED);
    bool active, drained, belongs;
    CHECK(!gb_services_owner_state(&old, &active, &drained) && !active && !drained &&
          !gb_services_owner_contains(&old, other, &belongs) && !belongs &&
          flock(witness, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK &&
          !gb_services_ack(blk_services, 1, cap, 6) &&
          !gb_services_owner_state(&old, &active, &drained) && drained &&
          !gb_services_owner_release(&old));
    CHECK(gb_services_block_prepare(blk_services, 1, 7, &read) == -ESTALE &&
          !flock(witness, LOCK_EX | LOCK_NB) && !gb_services_revoke(blk_services, 1, other) &&
          !gb_services_revoke(blk_services, 2, timer));
    CHECK(!gb_services_grant_prepared_block(blk_services, 3, witness, &info, 101, &cap));
    write.capability = cap;
    CHECK(!gb_services_block_prepare(blk_services, 3, 1, &write) && !gb_reactor_stop(blk_reactor) &&
          !gb_services_block_part(blk_services, 3, cap, 1, write.bytes));
    (void)blk_await_result(cap, 1, -ESHUTDOWN);
    CHECK(!gb_services_ack(blk_services, 3, cap, 1) && !gb_services_revoke(blk_services, 3, cap) &&
          !gb_services_destroy(&blk_services) && !gb_reactor_destroy(&blk_reactor) &&
          !unlink(path));
    puts("block service: bounded staging, late admission failure, short read, independent timers, "
         "64-bit discard and exact retirement after revocation passed");
}

/* ========================================================================== *
 * 7. asset_service_test                                                      *
 * ========================================================================== */

static struct gb_service_result ast_receive(struct gb_reactor *r, struct gb_services *s,
                                            gb_capability cap, uint64_t op, int status)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_service_result result;
        int n = gb_services_next(s, &result);
        CHECK(n >= 0);
        if (n) {
            CHECK(result.operation == op && result.capability == cap &&
                  result.kind == GB_CAP_ASSET && result.status == status &&
                  (!status || !result.bytes.length));
            return result;
        }
        struct gb_io_event events[4];
        size_t count;
        CHECK(test_now() < end && !gb_services_progress(s) &&
              !gb_reactor_poll(r, events, 4, end, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static void run_asset_service(void)
{
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag;
    CHECK(!gb_reactor_create(&reactor, &cfg, &diag) && !gb_services_create(&services, reactor));
    char path[] = "/tmp/gaybar-asset-XXXXXX";
    int writer = mkstemp(path), fd = open(path, O_RDONLY | O_CLOEXEC);
    const char text[] = "applicable";
    CHECK(writer >= 0 && fd >= 0 && !unlink(path) && write(writer, text, 10) == 10 &&
          !flock(fd, LOCK_SH | LOCK_NB));
    gb_capability cap;
    struct gb_service_grant grant;
    CHECK(!gb_services_grant_prepared_asset(services, 4, fd, 10, 3, 91, &cap) &&
          !gb_services_describe(services, 4, cap, &grant) && grant.kind == GB_CAP_ASSET &&
          grant.limit == 10 && grant.result_limit == 3 && grant.source == 91);
    struct gb_block_request disk = {cap, 0, 0, GB_BLOCK_FLUSH, 0, {}};
    CHECK(gb_services_block_prepare(services, 4, 1, &disk) == -EPERM &&
          gb_services_asset_read(services, 5, cap, 1, 0, 9) == -EPERM &&
          !gb_services_asset_read(services, 4, cap, 1, 2, UINT32_MAX));
    struct gb_service_result e = ast_receive(reactor, services, cap, 1, 0);
    CHECK(e.bytes.length == 3 && !memcmp(e.bytes.data, text + 2, 3) &&
          !gb_services_ack(services, 4, cap, 1) &&
          gb_services_asset_read(services, 4, cap, 2, 11, 4) == -ERANGE &&
          gb_services_asset_read(services, 4, cap, 2, 0, 4) == -ESTALE &&
          !gb_services_asset_read(services, 4, cap, 3, 9, 5));
    e = ast_receive(reactor, services, cap, 3, 0);
    CHECK(e.bytes.length == 1 && e.bytes.data[0] == text[9] &&
          !gb_services_ack(services, 4, cap, 3) &&
          !gb_services_asset_read(services, 4, cap, 4, 10, 1));
    CHECK(!ast_receive(reactor, services, cap, 4, 0).bytes.length &&
          !gb_services_ack(services, 4, cap, 4));
    CHECK(!ftruncate(writer, 3) && !gb_services_asset_read(services, 4, cap, 5, 2, 3));
    (void)ast_receive(reactor, services, cap, 5, -EIO);
    CHECK(!gb_services_ack(services, 4, cap, 5) &&
          !gb_services_asset_read(services, 4, cap, 6, 0, 1) &&
          !gb_services_revoke(services, 4, cap));
    (void)ast_receive(reactor, services, cap, 6, -ECANCELED);
    CHECK(flock(writer, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK &&
          !gb_services_ack(services, 4, cap, 6) && !flock(writer, LOCK_EX | LOCK_NB) &&
          gb_services_asset_read(services, 4, cap, 7, 0, 1) == -ESTALE);
    /* File-backed capture may return a private O_RDWR temporary description. The
     * WebAssembly storage grant still exposes only its read operation. */
    uint8_t retained[512] = {91}, replacement[512] = {42};
    CHECK(ftruncate(writer, sizeof(retained)) == 0 &&
          pwrite(writer, retained, sizeof(retained), 0) == (ssize_t)sizeof(retained));
    int private_fd = fcntl(writer, F_DUPFD_CLOEXEC, 3);
    CHECK(private_fd >= 0 && (fcntl(private_fd, F_GETFL) & O_ACCMODE) == O_RDWR);
    CHECK(!gb_services_grant_prepared_asset(services, 4, private_fd, sizeof(retained), 512, 92,
                                            &cap));
    struct gb_block_request change = {
        cap, 0, sizeof(replacement), GB_BLOCK_WRITE, 0, {replacement, sizeof(replacement)}};
    CHECK(gb_services_block_prepare(services, 4, 1, &change) == -EPERM);
    change = (struct gb_block_request){cap, 0, sizeof(retained), GB_BLOCK_DISCARD, 0, {}};
    CHECK(gb_services_block_prepare(services, 4, 1, &change) == -EPERM);
    CHECK(!gb_services_asset_read(services, 4, cap, 1, 0, sizeof(retained)));
    struct gb_service_result secured = ast_receive(reactor, services, cap, 1, 0);
    CHECK(secured.bytes.length == sizeof(retained) &&
          !memcmp(secured.bytes.data, retained, sizeof(retained)) &&
          !gb_services_ack(services, 4, cap, 1) && !gb_services_revoke(services, 4, cap));
    CHECK(!close(writer) && !gb_services_destroy(&services) && !gb_reactor_destroy(&reactor));
    puts("asset grants: non-sector extents, capped reads, explicit EOF, short source, identity, "
         "rights and lock retirement passed");
}

/* ========================================================================== *
 * 8. stream_test                                                             *
 * ========================================================================== */

static struct gb_reactor *str_reactor;
struct str_observer {
    struct gb_stream *stream;
    unsigned notifications;
    bool queued;
};
static struct str_observer *str_observed;

static void str_changed(void *owner)
{
    struct str_observer *o = owner;
    o->queued = true;
    ++o->notifications;
    struct gb_stream_status status;
    CHECK(gb_stream_status(o->stream, &status) == -EBUSY &&
          gb_stream_read(o->stream, UINT64_MAX) == -EBUSY &&
          gb_stream_stop(o->stream, -ECANCELED) == -EBUSY &&
          gb_stream_observe(o->stream, nullptr, nullptr) == -EBUSY);
}

static void str_drive(struct gb_stream *s)
{
    if (!str_observed || str_observed->stream != s || str_observed->queued) {
        if (str_observed && str_observed->stream == s)
            str_observed->queued = false;
        CHECK(gb_stream_progress(s) == 0);
    }
}

static void str_turn(struct gb_stream *s, bool wait)
{
    str_drive(s);
    struct gb_stream_status status;
    CHECK(gb_stream_status(s, &status) == 0);
    uint64_t end = wait && !status.runnable ? test_deadline() : 0;
    if (end && status.retry_at && status.retry_at < end)
        end = status.retry_at;
    struct gb_io_event events[16];
    size_t count;
    CHECK(gb_reactor_poll(str_reactor, events, 16, end, &count) == 0);
    for (size_t i = 0; i < count; ++i) {
        int accepted = gb_event_dispatch(&events[i]);
        if (accepted)
            fprintf(stderr, "stream dispatch: error=%d owner=%llu ticket=%llu result=%d flags=%u\n",
                    accepted, (unsigned long long)events[i].owner,
                    (unsigned long long)events[i].ticket, events[i].result, events[i].flags);
        CHECK(!accepted);
    }
}

static struct gb_stream_result str_one(struct gb_stream *s)
{
    uint64_t end = test_deadline();
    for (;;) {
        str_drive(s);
        struct gb_stream_result result;
        int got = gb_stream_next(s, &result);
        CHECK(got >= 0 && test_now() < end);
        if (got)
            return result;
        str_turn(s, true);
    }
}

static void str_close_stream(struct gb_stream **handle, bool acknowledge)
{
    struct gb_stream *s = *handle;
    CHECK(gb_stream_stop(s, -ECANCELED) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        str_drive(s);
        if (acknowledge) {
            struct gb_stream_result result;
            int got;
            while ((got = gb_stream_next(s, &result)) > 0)
                CHECK(gb_stream_ack(s, result.direction, result.operation) == 0);
            CHECK(!got);
        }
        struct gb_stream_status status;
        CHECK(gb_stream_status(s, &status) == 0 && test_now() < end);
        if (status.closed)
            break;
        str_turn(s, true);
    }
    if (acknowledge)
        CHECK(gb_stream_destroy(handle) == 0 && !*handle);
}

struct str_endpoint {
    struct sockaddr_storage address;
    socklen_t length;
    int listener;
};

static struct str_endpoint str_listener(int family)
{
    struct str_endpoint e = {.listener =
                                 socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    CHECK(e.listener >= 0);
    if (family == AF_UNIX) {
        static unsigned serial;
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        int n = snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "gaybar-stream-%ld-%u",
                         (long)getpid(), ++serial);
        CHECK(n > 0 && (size_t)n < sizeof(address.sun_path) - 1);
        e.length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
        memcpy(&e.address, &address, e.length);
    } else if (family == AF_INET) {
        struct sockaddr_in address = {.sin_family = AF_INET,
                                      .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        e.length = sizeof(address);
        memcpy(&e.address, &address, sizeof(address));
    } else {
        struct sockaddr_in6 address = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
        e.length = sizeof(address);
        memcpy(&e.address, &address, sizeof(address));
    }
    CHECK(bind(e.listener, (struct sockaddr *)&e.address, e.length) == 0 &&
          listen(e.listener, 8) == 0);
    CHECK(getsockname(e.listener, (struct sockaddr *)&e.address, &e.length) == 0);
    return e;
}

static struct gb_stream_options str_options(int family)
{
    return (struct gb_stream_options){.owner = 80,
                                      .generation = 900,
                                      .connect_operation = 17,
                                      .deadline_ns = test_deadline(),
                                      .receive_bytes = 7,
                                      .send_bytes = 1 << 20,
                                      .socket_send_bytes = 4096,
                                      .no_delay = family != AF_UNIX};
}

static void *str_foreign(void *owner)
{
    struct gb_stream *s = owner;
    struct gb_stream_status status;
    CHECK(gb_stream_status(s, &status) == -EXDEV && gb_stream_read(s, 500) == -EXDEV &&
          gb_stream_stop(s, -ECANCELED) == -EXDEV);
    return nullptr;
}

static void str_transfer(int family)
{
    unsigned before = sv_descriptors();
    struct str_endpoint e = str_listener(family);
    struct gb_stream *s = nullptr;
    struct gb_stream_options o = str_options(family);
    CHECK(gb_stream_start(&s, str_reactor, (struct sockaddr *)&e.address, e.length, &o) == 0);
    struct str_observer observer = {.stream = s};
    str_observed = &observer;
    CHECK(gb_stream_observe(s, str_changed, &observer) == 0 && observer.queued &&
          observer.notifications == 1);
    memset(&e.address, 0xa5, sizeof(e.address));
    CHECK(gb_stream_read(s, 1) == -ENOTCONN && gb_stream_read(s, 1) == -ESTALE);
    struct gb_stream_result event = str_one(s);
    CHECK(event.direction == GB_STREAM_CONNECT && event.operation == 17 &&
          event.generation == 900 && event.observed_ns && !event.status &&
          gb_stream_ack(s, event.direction, event.operation) == 0);
    int peer = accept4(e.listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    CHECK(peer >= 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, str_foreign, s) == 0 &&
          pthread_join(thread, nullptr) == 0);
    uint8_t *data = malloc(1 << 20);
    CHECK(data);
    for (uint32_t i = 0; i < (1 << 20); ++i)
        data[i] = (uint8_t)(i * 17u + i / 97u);
    CHECK(gb_stream_write(s, 1, (struct gb_bytes){data, 1 << 20}) == 0);
    memset(data, 0, 1 << 20);
    free(data);
    CHECK(gb_stream_read(s, 2) == 0 && gb_stream_read(s, 3) == -EBUSY &&
          gb_stream_write(s, 2, GB_BYTES_LITERAL("later")) == -EBUSY);
    CHECK(send(peer, "OK MPD ", 7, MSG_NOSIGNAL) == 7);
    event = str_one(s);
    CHECK(event.direction == GB_STREAM_READ && event.operation == 2 && !event.status &&
          event.bytes.length == 7 && !memcmp(event.bytes.data, "OK MPD ", 7));
    struct gb_bytes held = event.bytes;
    CHECK(gb_stream_ack(s, GB_STREAM_READ, 999) == -ESTALE &&
          gb_stream_write(s, 2, GB_BYTES_LITERAL("duplicate")) == -ESTALE);
    uint32_t received = 0;
    bool sent = false;
    uint64_t end = test_deadline();
    while (received < (1 << 20) || !sent) {
        uint8_t buffer[16384];
        ssize_t n = recv(peer, buffer, sizeof(buffer), 0);
        CHECK(n > 0 || (n < 0 && errno == EAGAIN));
        if (n > 0) {
            for (uint32_t i = 0; i < (uint32_t)n; ++i) {
                uint32_t position = received + i;
                CHECK(buffer[i] == (uint8_t)(position * 17u + position / 97u));
            }
            received += (uint32_t)n;
        }
        str_turn(s, false);
        int got = gb_stream_next(s, &event);
        CHECK(got >= 0 && test_now() < end);
        if (got) {
            CHECK(!sent && event.direction == GB_STREAM_WRITE && event.operation == 1 &&
                  !event.status && event.transferred == (1 << 20));
            CHECK(gb_stream_ack(s, event.direction, event.operation) == 0);
            sent = true;
        }
        CHECK(held.length == 7 && !memcmp(held.data, "OK MPD ", 7));
    }
    CHECK(gb_stream_ack(s, GB_STREAM_READ, 2) == 0 &&
          gb_stream_ack(s, GB_STREAM_READ, 2) == -ESTALE);
    CHECK(gb_stream_read(s, 4) == 0 && gb_stream_progress(s) == 0 &&
          gb_reactor_flush(str_reactor) >= 0 && gb_stream_cancel(s, GB_STREAM_READ, 3) == -ESTALE &&
          gb_stream_cancel(s, GB_STREAM_READ, 4) == 0);
    event = str_one(s);
    CHECK(event.direction == GB_STREAM_READ && event.status == -ECANCELED && !event.bytes.length &&
          !event.eof);
    CHECK(gb_stream_ack(s, event.direction, event.operation) == 0 && gb_stream_read(s, 5) == 0);
    CHECK(shutdown(peer, SHUT_WR) == 0);
    event = str_one(s);
    CHECK(event.direction == GB_STREAM_READ && !event.status && event.eof && !event.bytes.length &&
          gb_stream_ack(s, event.direction, event.operation) == 0 &&
          gb_stream_read(s, 6) == -ENODATA);
    CHECK(gb_stream_write(s, 3, GB_BYTES_LITERAL("after EOF")) == 0);
    event = str_one(s);
    CHECK(event.direction == GB_STREAM_WRITE && !event.status && event.transferred == 9 &&
          gb_stream_ack(s, event.direction, event.operation) == 0);
    str_drive(s);
    unsigned notifications = observer.notifications;
    for (unsigned i = 0; i < 100; ++i)
        CHECK(gb_stream_progress(s) == 0 && observer.notifications == notifications);
    str_close_stream(&s, true);
    CHECK(observer.notifications > notifications);
    str_observed = nullptr;
    CHECK(close(peer) == 0 && close(e.listener) == 0 && sv_descriptors() == before);
}

static void str_cancellations(void)
{
    unsigned before = sv_descriptors();
    for (unsigned phase = 0; phase < 4; ++phase) {
        struct str_endpoint e = str_listener(AF_UNIX);
        struct gb_stream_options o = str_options(AF_UNIX);
        struct gb_stream *s;
        CHECK(gb_stream_start(&s, str_reactor, (struct sockaddr *)&e.address, e.length, &o) == 0);
        if (phase == 1)
            CHECK(gb_reactor_flush(str_reactor) >= 0);
        if (phase == 2)
            str_turn(s, true);
        if (phase == 3) {
            struct gb_stream_result result = str_one(s);
            CHECK(!result.status && gb_stream_ack(s, result.direction, result.operation) == 0);
            CHECK(gb_stream_read(s, 1) == 0 && gb_stream_progress(s) == 0 &&
                  gb_reactor_flush(str_reactor) >= 0);
        }
        str_close_stream(&s, true);
        CHECK(close(e.listener) == 0);
    }
    struct str_endpoint e = str_listener(AF_UNIX);
    struct gb_stream_options o = str_options(AF_UNIX);
    o.deadline_ns = 1;
    struct gb_stream *s;
    CHECK(gb_stream_start(&s, str_reactor, (struct sockaddr *)&e.address, e.length, &o) == 0);
    struct gb_stream_result result = str_one(s);
    CHECK(result.direction == GB_STREAM_CONNECT && result.status == -ETIMEDOUT);
    str_close_stream(&s, false);
    CHECK(gb_stream_destroy(&s) == -EBUSY &&
          gb_stream_ack(s, result.direction, result.operation) == 0 && gb_stream_destroy(&s) == 0 &&
          close(e.listener) == 0);
    CHECK(sv_descriptors() == before);
}

static void run_stream_basic(void)
{
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&str_reactor, &config, &diagnostic) == 0);
    str_transfer(AF_UNIX);
    str_transfer(AF_INET);
    str_transfer(AF_INET6);
    str_cancellations();
    CHECK(gb_reactor_destroy(&str_reactor) == 0);
    puts("duplex streams: raw socket/connect, copied endpoint/send input, IPv4/IPv6/Unix, partial "
         "sends, independent reads, receive leases, cancellation, EOF, deadlines and retirement "
         "passed");
}

/* ========================================================================== *
 * 9. stream_fault_test                                                       *
 * ========================================================================== */

static struct gb_reactor *stf_reactor;
static struct sockaddr_un stf_address;
static struct gb_stream_options stf_options;

static void stf_events(void)
{
    struct gb_io_event batch[16];
    size_t count;
    stf_in_reactor_poll = true;
    int r = gb_reactor_poll(stf_reactor, batch, 16, test_now() + 1'000'000, &count);
    stf_in_reactor_poll = false;
    CHECK(r == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&batch[i]) == 0);
}

static void stf_drain(struct gb_stream **handle, int expected)
{
    struct gb_stream *s = *handle;
    uint64_t end = test_deadline();
    bool saw = expected == 0;
    CHECK(gb_stream_stop(s, -ECANCELED) == 0);
    while (s->stage != GB_STREAM_STAGE_CLOSED || s->ready_head != GB_STREAM_NO_DIRECTION) {
        CHECK(gb_stream_progress(s) == 0 && test_now() < end);
        struct gb_stream_result result;
        int got;
        while ((got = gb_stream_next(s, &result)) > 0) {
            if (expected) {
                CHECK(result.status == expected);
                saw = true;
            }
            CHECK(gb_stream_ack(s, result.direction, result.operation) == 0);
        }
        CHECK(!got);
        if (s->stage != GB_STREAM_STAGE_CLOSED)
            stf_events();
    }
    CHECK(saw && gb_stream_destroy(handle) == 0);
}

static struct gb_stream *stf_connected(void)
{
    struct gb_stream *s;
    stf_options.deadline_ns = test_deadline();
    CHECK(gb_stream_start(&s, stf_reactor, (struct sockaddr *)&stf_address, sizeof(stf_address),
                          &stf_options) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(gb_stream_progress(s) == 0 && test_now() < end);
        struct gb_stream_result result;
        int got = gb_stream_next(s, &result);
        CHECK(got >= 0);
        if (got) {
            CHECK(result.direction == GB_STREAM_CONNECT && !result.status &&
                  gb_stream_ack(s, result.direction, result.operation) == 0);
            return s;
        }
        stf_events();
    }
}

static void run_stream_fault(void)
{
    stf_fault = STF_NONE;
    stf_controlled_clock = false;
    stf_cancels = 0;
    g_sv_wrap_mode = SV_WRAP_STREAM_FAULT;

    unsigned before = sv_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&stf_reactor, &config, &diagnostic) == 0);
    int listener_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    memset(&stf_address, 0, sizeof(stf_address));
    stf_address.sun_family = AF_UNIX;
    CHECK(snprintf(stf_address.sun_path + 1, sizeof(stf_address.sun_path) - 1,
                   "gb-stream-fault-%ld", (long)getpid()) > 0);
    CHECK(listener_fd >= 0 &&
          bind(listener_fd, (struct sockaddr *)&stf_address, sizeof(stf_address)) == 0 &&
          listen(listener_fd, 32) == 0);
    stf_options = (struct gb_stream_options){.owner = 777,
                                             .generation = 9,
                                             .connect_operation = 1,
                                             .deadline_ns = test_deadline(),
                                             .receive_bytes = 1024,
                                             .send_bytes = 4096};
    for (stf_fault = STF_ALLOCATE; stf_fault <= STF_DEADLINE; ++stf_fault) {
        struct gb_stream *s = nullptr;
        CHECK(gb_stream_start(&s, stf_reactor, (struct sockaddr *)&stf_address, sizeof(stf_address),
                              &stf_options) == -ENOMEM);
        if (stf_fault == STF_DEADLINE) {
            CHECK(s);
            stf_drain(&s, -ENOMEM);
        } else
            CHECK(!s);
    }
    const enum stf_fault startup[] = {STF_ADOPT, STF_CONNECT, STF_CLOCK};
    for (unsigned i = 0; i < sizeof(startup) / sizeof(startup[0]); ++i) {
        stf_fault = STF_NONE;
        struct gb_stream *s;
        CHECK(gb_stream_start(&s, stf_reactor, (struct sockaddr *)&stf_address, sizeof(stf_address),
                              &stf_options) == 0);
        stf_fault = startup[i];
        uint64_t end = test_deadline();
        while (!s->stopping) {
            CHECK(gb_stream_progress(s) == 0 && test_now() < end);
            stf_events();
        }
        stf_fault = STF_NONE;
        stf_drain(&s, startup[i] == STF_CLOCK ? -EIO : -ENOMEM);
    }
    struct gb_stream *s = stf_connected();
    stf_fault = STF_ALLOCATE;
    CHECK(gb_stream_write(s, 1, GB_BYTES_LITERAL("status\n")) == -ENOMEM &&
          s->stage == GB_STREAM_STAGE_OPEN &&
          s->lanes[GB_STREAM_WRITE].phase == GB_STREAM_PHASE_IDLE && !s->send_capacity);
    stf_fault = STF_NONE;
    CHECK(gb_stream_write(s, 1, GB_BYTES_LITERAL("status\n")) == -ESTALE &&
          gb_stream_write(s, 2, GB_BYTES_LITERAL("status\n")) == 0);
    stf_fault = STF_SUBMIT;
    CHECK(gb_stream_progress(s) == 0 && !s->stopping);
    struct gb_stream_result result;
    CHECK(gb_stream_next(s, &result) == 1 && result.status == -ENOMEM && !result.transferred &&
          gb_stream_ack(s, result.direction, result.operation) == 0);
    stf_fault = STF_NONE;
    CHECK(gb_stream_read(s, 1) == 0 && gb_stream_progress(s) == 0 &&
          gb_reactor_flush(stf_reactor) >= 0);
    stf_fault = STF_CANCEL;
    stf_controlled_clock = true;
    stf_now_ns = test_now();
    CHECK(gb_stream_stop(s, -ECANCELED) == 0 && gb_stream_progress(s) == 0);
    struct gb_stream_status state;
    CHECK(gb_stream_status(s, &state) == 0 && state.retry_at > stf_now_ns && !state.closed &&
          !state.runnable);
    unsigned attempts = stf_cancels;
    for (unsigned i = 0; i < 100; ++i)
        CHECK(gb_stream_progress(s) == 0 && stf_cancels == attempts);
    stf_now_ns = state.retry_at;
    CHECK(gb_stream_progress(s) == 0 && stf_cancels == attempts + 1);
    stf_fault = STF_NONE;
    stf_controlled_clock = false;
    s->retry_at = 0;
    stf_drain(&s, -ECANCELED);
    s = stf_connected();
    CHECK(gb_stream_stop(s, -ECANCELED) == 0);
    stf_fault = STF_CLOSE;
    CHECK(gb_stream_progress(s) == -EINTR && s->stage == GB_STREAM_STAGE_CLOSED && !s->source);
    stf_fault = STF_NONE;
    CHECK(gb_stream_progress(s) == 0 && gb_stream_destroy(&s) == 0);
    CHECK(close(listener_fd) == 0 && gb_reactor_destroy(&stf_reactor) == 0 &&
          sv_descriptors() == before);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("stream faults: startup allocation/descriptor/deadline/connect failures, observed-clock "
         "failure, lazy send admission, submission recovery, cancellation backoff and consumed "
         "close errors passed");
}

/* ========================================================================== *
 * 10. service_stream_test                                                    *
 * ========================================================================== */

static struct gb_reactor *sstr_reactor;
static struct gb_services *sstr_services;

static void sstr_turn(bool wait)
{
    CHECK(gb_services_progress(sstr_services) == 0);
    uint64_t end = wait ? test_now() + 20'000'000 : 0;
    CHECK(gb_services_wait_deadline(sstr_services, end, &end) == 0);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(sstr_reactor, events, 32, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static struct gb_service_result sstr_one(void)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(gb_services_progress(sstr_services) == 0 && test_now() < end);
        struct gb_service_result event;
        int got = gb_services_next(sstr_services, &event);
        CHECK(got >= 0);
        if (got) {
            CHECK(gb_services_validate_result(sstr_services, &event) == 0);
            return event;
        }
        sstr_turn(true);
    }
}

static void sstr_ack(struct gb_service_result event)
{
    CHECK(gb_services_ack(sstr_services, event.owner, event.capability, event.operation) == 0);
}

struct sstr_channels {
    gb_capability close, read, write;
};

static struct sstr_channels sstr_opened(struct gb_service_result event, gb_capability root,
                                        uint64_t operation)
{
    CHECK(event.kind == GB_CAP_ENDPOINT && event.capability == root &&
          event.operation == operation && event.source_id == 42 && !event.status &&
          event.bytes.length == 32);
    struct sstr_channels c = {gb_get_u64(event.bytes.data), gb_get_u64(event.bytes.data + 8),
                              gb_get_u64(event.bytes.data + 16)};
    CHECK(c.close && c.read && c.write && gb_get_u32(event.bytes.data + 24) == 64 &&
          gb_get_u32(event.bytes.data + 28) == 8192);
    const gb_capability ids[] = {c.close, c.read, c.write};
    const enum gb_capability_kind kinds[] = {GB_CAP_STREAM_CLOSE, GB_CAP_STREAM_READ,
                                             GB_CAP_STREAM_WRITE};
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_service_grant grant;
        gb_capability parent;
        CHECK(gb_services_inspect(sstr_services, 10, ids[i], &grant, &parent) == 0 &&
              parent == root && grant.kind == kinds[i] && grant.source == c.close);
    }
    return c;
}

static void run_service_stream(void)
{
    unsigned before = sv_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&sstr_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&sstr_services, sstr_reactor) == 0);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "gb-cap-stream-%ld",
                   (long)getpid()) > 0 &&
          bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 &&
          listen(listener, 8) == 0);
    struct gb_endpoint_options options = {.connect_timeout_ns = 1'000'000'000,
                                          .connections = 2,
                                          .receive_bytes = 64,
                                          .send_bytes = 8192,
                                          .allocation_bytes = 8192};
    gb_capability endpoint;
    CHECK(gb_services_grant_endpoint(sstr_services, 10, (struct sockaddr *)&address,
                                     sizeof(address), 42, &options, &endpoint) == 0);
    struct gb_service_owner_lease lease = {0};
    CHECK(gb_services_owner_hold(sstr_services, 10, &lease) == 0);
    struct gb_service_grant grant;
    CHECK(gb_services_describe(sstr_services, 10, endpoint, &grant) == 0 &&
          grant.result_limit == 64 && grant.limit == 2);
    CHECK(gb_services_stream_open(sstr_services, 11, endpoint, 1) == -EPERM &&
          gb_services_stream_open(sstr_services, 10, endpoint, 1) == 0);
    struct gb_service_result first = sstr_one();
    struct sstr_channels a = sstr_opened(first, endpoint, 1);
    int peers[2];
    peers[0] = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    CHECK(peers[0] >= 0);
    CHECK(gb_services_stream_read(sstr_services, 10, a.read, 1) == 0 &&
          gb_services_stream_open(sstr_services, 10, endpoint, 2) == -EBUSY);
    CHECK(gb_services_cancel_request(sstr_services, 10, a.read, 2, 1) == 0 &&
          gb_services_cancel_request(sstr_services, 10, a.read, 2, 1) == -ESTALE);
    struct gb_service_result canceled = sstr_one();
    CHECK(canceled.kind == GB_CAP_STREAM_READ && canceled.operation == 1 &&
          canceled.status == -ECANCELED && !canceled.bytes.length);
    sstr_ack(canceled);
    sstr_ack(first);
    CHECK(gb_services_stream_open(sstr_services, 10, endpoint, 2) == -ESTALE &&
          gb_services_stream_open(sstr_services, 10, endpoint, 3) == 0);
    struct gb_service_result second = sstr_one();
    struct sstr_channels b = sstr_opened(second, endpoint, 3);
    sstr_ack(second);
    peers[1] = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    CHECK(peers[1] >= 0);
    CHECK(b.close != a.close && gb_services_stream_open(sstr_services, 10, endpoint, 4) == -ENOSPC);
    uint8_t large[8192] = {0};
    CHECK(gb_services_stream_write(sstr_services, 10, a.write, 1,
                                   (struct gb_bytes){large, sizeof(large)}) == -ENOSPC &&
          gb_services_stream_write(sstr_services, 10, a.write, 1, GB_BYTES_LITERAL("status\n")) ==
              -ESTALE &&
          gb_services_stream_write(sstr_services, 10, a.write, 2, GB_BYTES_LITERAL("status\n")) ==
              0 &&
          gb_services_stream_read(sstr_services, 10, a.read, 3) == 0);
    CHECK(send(peers[0], "OK MPD 0.24.18\n", 15, MSG_NOSIGNAL) == 15);
    struct gb_service_result read = {0};
    bool written = false;
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_service_result result = sstr_one();
        if (result.kind == GB_CAP_STREAM_READ)
            read = result;
        else {
            CHECK(result.kind == GB_CAP_STREAM_WRITE && !result.status &&
                  result.bytes.length == 8 && gb_get_u64(result.bytes.data) == 7);
            written = true;
            sstr_ack(result);
        }
    }
    CHECK(written && read.capability == a.read && read.operation == 3 && !read.status &&
          read.bytes.length == 15 && !memcmp(read.bytes.data, "OK MPD 0.24.18\n", 15));
    struct gb_service_result forged = read;
    ++forged.source_id;
    CHECK(gb_services_validate_result(sstr_services, &forged) == -EPROTO);
    CHECK(gb_services_defer(sstr_services, 10, read.capability, read.operation) == 0 &&
          gb_services_validate_result(sstr_services, &read) == -ESTALE);
    uint32_t resumed;
    bool pending;
    struct gb_service_result absent;
    CHECK(gb_services_next(sstr_services, &absent) == 0 &&
          gb_services_resume(&lease, 1, &resumed, &pending) == 0 && resumed == 1 && !pending);
    read = sstr_one();
    CHECK(gb_services_stream_close(sstr_services, 10, b.close, 1) == 0);
    struct gb_service_result closed = sstr_one();
    CHECK(closed.kind == GB_CAP_STREAM_CLOSE && !closed.status && closed.source_id == b.close);
    sstr_ack(closed);
    CHECK(gb_services_stream_read(sstr_services, 10, b.read, 1) == -ESTALE);
    CHECK(gb_services_stream_open(sstr_services, 10, endpoint, 5) == 0 &&
          gb_services_cancel_request(sstr_services, 10, endpoint, 6, 5) == 0);
    canceled = sstr_one();
    CHECK(canceled.kind == GB_CAP_ENDPOINT && canceled.operation == 5 &&
          canceled.status == -ECANCELED && !canceled.bytes.length);
    sstr_ack(canceled);
    CHECK(gb_services_owner_revoke(&lease) == 0 &&
          gb_services_stream_write(sstr_services, 10, a.write, 3, GB_BYTES_LITERAL("denied")) ==
              -ESHUTDOWN);
    gb_capability replacement;
    CHECK(gb_services_grant_endpoint(sstr_services, 10, (struct sockaddr *)&address,
                                     sizeof(address), 43, &options, &replacement) == 0);
    bool belongs, active, drained;
    CHECK(gb_services_owner_contains(&lease, replacement, &belongs) == 0 && !belongs);
    uint64_t end = test_deadline();
    for (;;) {
        sstr_turn(false);
        struct gb_service_result event;
        int got;
        while ((got = gb_services_next(sstr_services, &event)) > 0)
            sstr_ack(event);
        CHECK(!got && gb_services_owner_state(&lease, &active, &drained) == 0 && !active &&
              !drained && test_now() < end);
        struct gb_service_stats stats;
        CHECK(gb_services_stats(sstr_services, &stats) == 0);
        if (!stats.pending_owners && !stats.stream_jobs && !stats.stream_retries &&
            stats.operations == 1)
            break;
    }
    CHECK(gb_services_validate_result(sstr_services, &read) == 0 && read.bytes.length == 15 &&
          !memcmp(read.bytes.data, "OK MPD 0.24.18\n", 15));
    sstr_ack(read);
    CHECK(gb_services_owner_state(&lease, &active, &drained) == 0 && drained &&
          gb_services_owner_release(&lease) == 0);
    CHECK(gb_services_describe(sstr_services, 10, replacement, &grant) == 0 && grant.source == 43 &&
          gb_services_revoke(sstr_services, 10, replacement) == 0);
    for (;;) {
        CHECK(gb_services_progress(sstr_services) == 0);
        struct gb_service_stats stats;
        CHECK(gb_services_stats(sstr_services, &stats) == 0);
        if (!stats.capabilities && !stats.stream_jobs && !stats.stream_retries)
            break;
        CHECK(test_now() < end);
        sstr_turn(false);
    }
    CHECK(gb_services_destroy(&sstr_services) == 0 && gb_reactor_destroy(&sstr_reactor) == 0);
    CHECK(close(peers[0]) == 0 && close(peers[1]) == 0 && close(listener) == 0 &&
          sv_descriptors() == before);
    puts("stream capabilities: endpoint-derived authority, independent directions, aggregate "
         "quotas, result validation/defer/leases, cancellation, close, immediate revocation, "
         "same-owner regrant and complete retirement passed");
}

/* ========================================================================== *
 * 11. service_stream_fault_test                                              *
 * ========================================================================== */

static struct gb_reactor *ssf_reactor;
static struct gb_services *ssf_services;

static void ssf_turn(void)
{
    CHECK(gb_services_progress(ssf_services) == 0);
    struct gb_io_event events[32];
    size_t count;
    uint64_t end;
    CHECK(gb_services_wait_deadline(ssf_services, test_now() + 1'000'000, &end) == 0 &&
          gb_reactor_poll(ssf_reactor, events, 32, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void ssf_retire(uint64_t owner)
{
    CHECK(gb_services_revoke_owner(ssf_services, owner) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(gb_services_progress(ssf_services) == 0 && test_now() < end);
        struct gb_service_result event;
        int got;
        while ((got = gb_services_next(ssf_services, &event)) > 0)
            CHECK(gb_services_ack(ssf_services, event.owner, event.capability, event.operation) ==
                  0);
        CHECK(!got);
        struct gb_service_stats stats;
        CHECK(gb_services_stats(ssf_services, &stats) == 0);
        if (!stats.capabilities && !stats.operations && !stats.stream_jobs && !stats.stream_retries)
            break;
        ssf_turn();
    }
    CHECK(gb_services_destroy(&ssf_services) == 0);
}

static void ssf_scheduling(void)
{
    CHECK(gb_services_create(&ssf_services, ssf_reactor) == 0);
    enum { COUNT = 129 };
    struct connection *connections = __real_calloc(COUNT, sizeof(*connections));
    CHECK(connections);
    for (unsigned i = 0; i < COUNT; ++i)
        connections[i].job = (struct network_job){
            .services = ssf_services, .identity = i + 1, .kind = CONNECTION_JOB};
    uint64_t random = 173;
    for (unsigned step = 0; step < 20000; ++step) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        struct connection *c = &connections[random % COUNT];
        if ((random >> 8) % 3 == 0)
            gb_services__network_unqueue(&c->job);
        else if ((random >> 8) % 3 == 1)
            gb_services__network_queue(&c->job);
        else {
            struct gb_stream_status status = {.retry_at = (random >> 16) % 100000 + 1,
                                              .retry_error = -ENOMEM};
            gb_services__network_schedule(c, &status);
        }
        struct network_job *minimum = nullptr;
        uint64_t ready = 0, retry = 0;
        for (unsigned i = 0; i < COUNT; ++i) {
            struct network_job *job = &connections[i].job;
            ready += job->place == NETWORK_READY;
            if (job->place == NETWORK_RETRY) {
                ++retry;
                if (!minimum || job->deadline < minimum->deadline ||
                    (job->deadline == minimum->deadline && job->identity < minimum->identity))
                    minimum = job;
            }
        }
        CHECK(ssf_services->network_first == minimum &&
              ssf_services->network_ready_count == ready &&
              ssf_services->network_retry_count == retry);
        struct network_job *previous = nullptr, *job = ssf_services->network_head;
        uint64_t seen = 0;
        while (job) {
            CHECK(job->place == NETWORK_READY && job->link.queue.previous == previous &&
                  ++seen <= COUNT);
            previous = job;
            job = job->link.queue.next;
        }
        CHECK(seen == ready && previous == ssf_services->network_tail &&
              gb_services__network_deadline(ssf_services) == (ready     ? 0
                                                              : minimum ? minimum->deadline
                                                                        : UINT64_MAX));
    }
    for (unsigned i = 0; i < COUNT; ++i)
        gb_services__network_unqueue(&connections[i].job);
    __real_free(connections);
    CHECK(gb_services_destroy(&ssf_services) == 0);
}

static void run_service_stream_fault(void)
{
    ssf_allocation_count = ssf_failure = 0;
    ssf_partial_start = false;
    g_sv_wrap_mode = SV_WRAP_SERVICE_STREAM_FAULT;

    unsigned before = sv_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&ssf_reactor, &config, &diagnostic) == 0);
    ssf_scheduling();
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "gb-cap-fault-%ld",
                   (long)getpid()) > 0);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 &&
          listen(listener, 8) == 0);
    struct gb_endpoint_options options = {.connect_timeout_ns = 2'000'000'000,
                                          .allocation_bytes = 1 << 20,
                                          .connections = 2,
                                          .receive_bytes = 1024,
                                          .send_bytes = 65536};
    unsigned grant_points = 0;
    for (unsigned point = 1;; ++point) {
        ssf_failure = 0;
        CHECK(gb_services_create(&ssf_services, ssf_reactor) == 0);
        ssf_allocation_count = 0;
        ssf_failure = point;
        gb_capability cap = 99;
        int r = gb_services_grant_endpoint(ssf_services, 44, (struct sockaddr *)&address,
                                           sizeof(address), 22, &options, &cap);
        ssf_failure = 0;
        CHECK(!r || (r == -ENOMEM && !cap));
        ssf_retire(44);
        if (!r)
            break;
        ++grant_points;
    }
    unsigned open_points = 0;
    for (unsigned point = 1;; ++point) {
        ssf_failure = 0;
        CHECK(gb_services_create(&ssf_services, ssf_reactor) == 0);
        gb_capability endpoint;
        CHECK(gb_services_grant_endpoint(ssf_services, 44, (struct sockaddr *)&address,
                                         sizeof(address), 22, &options, &endpoint) == 0);
        for (unsigned i = 0; i < 254; ++i) {
            gb_capability timer;
            CHECK(gb_services_grant_timer(ssf_services, 44, 0, &timer) == 0);
        }
        ssf_allocation_count = 0;
        ssf_failure = point;
        int r = gb_services_stream_open(ssf_services, 44, endpoint, 1);
        ssf_failure = 0;
        CHECK(!r || r == -ENOMEM);
        struct capability *root;
        CHECK(gb_services__lookup(ssf_services, 44, endpoint, &root) == 0);
        if (r) {
            struct endpoint *e = root->network.owner;
            CHECK(!e->opening && !e->first && !e->connections && e->references == 1 &&
                  e->used == sizeof(*e));
            CHECK(root->phase == IDLE && !ssf_services->operations && ssf_services->live == 255);
            CHECK(root->last_operation == 1 &&
                  gb_services_stream_open(ssf_services, 44, endpoint, 1) == -ESTALE);
        }
        ssf_retire(44);
        if (!r)
            break;
        ++open_points;
    }
    CHECK(grant_points == 4 && open_points == 3);
    CHECK(gb_services_create(&ssf_services, ssf_reactor) == 0);
    gb_capability endpoint;
    CHECK(gb_services_grant_endpoint(ssf_services, 44, (struct sockaddr *)&address, sizeof(address),
                                     22, &options, &endpoint) == 0);
    ssf_partial_start = true;
    CHECK(gb_services_stream_open(ssf_services, 44, endpoint, 1) == 0);
    ssf_partial_start = false;
    uint64_t end = test_deadline();
    for (;;) {
        ssf_turn();
        CHECK(test_now() < end);
        struct gb_service_result event;
        int got = gb_services_next(ssf_services, &event);
        CHECK(got >= 0);
        if (!got)
            continue;
        CHECK(event.kind == GB_CAP_ENDPOINT && event.status == -ENOMEM && !event.bytes.length &&
              gb_services_validate_result(ssf_services, &event) == 0);
        CHECK(gb_services_ack(ssf_services, event.owner, event.capability, event.operation) == 0);
        break;
    }
    ssf_retire(44);
    CHECK(close(listener) == 0 && gb_reactor_destroy(&ssf_reactor) == 0 &&
          sv_descriptors() == before);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("stream capability faults: randomized queue/retry transitions, every endpoint/family "
         "allocation_count, cross-chunk/directory rollback, consumed operation IDs, partial native "
         "startup and exact resource retirement passed");
}

/* ========================================================================== *
 * 12. clock_queue_test                                                       *
 * ========================================================================== */

static uint64_t cq_realtime(void)
{
    struct timespec time;
    CHECK(!__real_clock_gettime(CLOCK_REALTIME, &time));
    return (uint64_t)time.tv_sec * 1'000'000'000 + (uint64_t)time.tv_nsec;
}

static void cq_progress(struct gb_reactor *r, struct gb_clock_queue *q, uint64_t end)
{
    CHECK(test_now() < end && !gb_clock_queue_progress(q));
    uint64_t wake;
    CHECK(!gb_clock_queue_wait_deadline(q, end, &wake));
    struct gb_io_event events[8];
    size_t count;
    CHECK(!gb_reactor_poll(r, events, 8, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_clock_observation cq_take(struct gb_reactor *r, struct gb_clock_queue *q,
                                           struct gb_clock_wait *expected, int status)
{
    struct gb_clock_wait *wait;
    struct gb_clock_observation observation;
    int result, rnext;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_clock_queue_progress(q));
        rnext = gb_clock_queue_next(q, &wait, &observation, &result);
        CHECK(rnext >= 0);
        if (rnext)
            break;
        cq_progress(r, q, end);
    }
    CHECK(wait == expected && !wait->queue && result == status);
    return observation;
}

static void cq_quiesce(struct gb_reactor *r, struct gb_clock_queue *q)
{
    uint64_t end = test_deadline();
    CHECK(!gb_clock_queue_progress(q));
    while (!gb_clock_queue_idle(q))
        cq_progress(r, q, end);
}

static void run_clock_queue(void)
{
    cq_realtime_reads = cq_fail_watches = cq_fail_cancels = 0;
    cq_fail_sample = cq_fail_allocate = cq_fail_duplicate = false;
    cq_failed_fd = -1;
    cq_last_watch = cq_last_cancel = 0;
    cq_fixed_realtime = 0;
    g_sv_wrap_mode = SV_WRAP_CLOCK_QUEUE;

    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    struct gb_clock_queue *q = nullptr, *other = nullptr;
    cq_fail_allocate = true;
    CHECK(gb_clock_queue_create(&q, r, 17, 1 << 20) == -ENOMEM && !q);
    cq_fail_duplicate = true;
    CHECK(gb_clock_queue_create(&q, r, 17, 1 << 20) == -EMFILE && !q &&
          fcntl(cq_failed_fd, F_GETFD) == -1 && errno == EBADF);
    CHECK(!gb_clock_queue_create(&q, r, 17, 1 << 20));
    size_t bytes = gb_clock_queue_allocation(q);
    CHECK(!gb_clock_queue_destroy(&q) && gb_clock_queue_create(&q, r, 18, bytes - 1) == -ENOSPC &&
          !q && !gb_clock_queue_create(&q, r, 18, bytes) &&
          !gb_clock_queue_create(&other, r, 19, bytes));
    enum { COUNT = 4096 };
    struct gb_clock_wait *waits = __real_calloc(COUNT, sizeof(*waits));
    CHECK(waits);
    for (unsigned i = 0; i < COUNT; ++i)
        CHECK(!gb_clock_queue_begin(q, &waits[i], &waits[i], 0, UINT64_MAX));
    CHECK(gb_clock_queue_destroy(&q) == -EBUSY && q &&
          gb_clock_queue_begin(q, &waits[0], nullptr, 0, 0) == -EALREADY &&
          gb_clock_queue_cancel(other, &waits[0]) == -EXDEV);
    struct gb_clock_wait copy = waits[0];
    CHECK(gb_clock_queue_cancel(q, &copy) == -ESTALE && waits[0].queue == q);
    unsigned reads = cq_realtime_reads;
    CHECK(!gb_clock_queue_progress(q) && cq_realtime_reads == reads + 1);
    struct gb_clock_observation first = {};
    for (unsigned i = 0; i < COUNT; ++i) {
        struct gb_clock_wait *wait;
        struct gb_clock_observation observation;
        int status;
        CHECK(gb_clock_queue_next(q, &wait, &observation, &status) == 1 && !status &&
              wait == &waits[i] && wait->owner == wait && !wait->queue && !observation.changes);
        if (!i)
            first = observation;
        CHECK(observation.generation == first.generation &&
              observation.realtime == first.realtime && observation.boottime == first.boottime &&
              observation.monotonic_before == first.monotonic_before &&
              observation.monotonic_after == first.monotonic_after &&
              cq_realtime_reads == reads + 1);
    }
    cq_fixed_realtime = cq_realtime() + 1'000'000'000;
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, 0, 0) &&
          !gb_clock_queue_begin(q, &waits[1], nullptr, 0, 0) && !gb_clock_queue_progress(q));
    struct gb_clock_wait *completed;
    struct gb_clock_observation batch, fresh, retained;
    int completion_status;
    CHECK(gb_clock_queue_next(q, &completed, &batch, &completion_status) == 1 &&
          !completion_status);
    cq_fixed_realtime += 1'000'000'000;
    CHECK(!gb_clock_queue_observe(q, &fresh) && fresh.realtime == cq_fixed_realtime);
    unsigned sampled = cq_realtime_reads;
    CHECK(!gb_clock_queue_progress(q) && cq_realtime_reads == sampled &&
          gb_clock_queue_next(q, &completed, &retained, &completion_status) == 1 &&
          !completion_status && retained.realtime == batch.realtime &&
          retained.monotonic_after == batch.monotonic_after);
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, cq_fixed_realtime) &&
          !gb_clock_queue_observe(q, &fresh));
    sampled = cq_realtime_reads;
    CHECK(!gb_clock_queue_progress(q) && cq_realtime_reads == sampled &&
          gb_clock_queue_next(q, &completed, &retained, &completion_status) == 1 &&
          !completion_status && retained.monotonic_after == fresh.monotonic_after);
    cq_fixed_realtime = 0;
    cq_quiesce(r, q);

    CHECK(gb_clock_queue_begin(q, &waits[0], nullptr, first.generation + 1, 0) == -ESTALE &&
          gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, INT64_MAX + UINT64_C(1)) ==
              -ERANGE);
    uint64_t now = cq_realtime();
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, now + 20'000'000) &&
          !gb_clock_queue_begin(q, &waits[1], nullptr, first.generation, now + 5'000'000) &&
          !gb_clock_queue_begin(q, &waits[2], nullptr, first.generation, UINT64_MAX));
    struct gb_clock_observation event = cq_take(r, q, &waits[1], 0);
    CHECK(event.changes == GB_CLOCK_DEADLINE && event.realtime >= now + 5'000'000);
    event = cq_take(r, q, &waits[0], 0);
    CHECK(event.changes == GB_CLOCK_DEADLINE && event.realtime >= now + 20'000'000);
    CHECK(!gb_clock_queue_cancel(q, &waits[2]) && gb_clock_queue_cancel(q, &waits[2]) == -ENOENT);
    cq_quiesce(r, q);

    cq_fixed_realtime = cq_realtime();
    uint64_t due = cq_fixed_realtime + 1'000'000'000;
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, due) &&
          !gb_clock_queue_progress(q));
    cq_fixed_realtime += 2'000'000'000;
    CHECK(!gb_clock_queue_begin(q, &waits[1], nullptr, 0, 0));
    bool timer_seen = false;
    for (unsigned i = 0; i < 2 && !timer_seen; ++i) {
        struct gb_clock_wait *wait;
        int status;
        CHECK(!gb_clock_queue_progress(q) && gb_clock_queue_next(q, &wait, &event, &status) == 1 &&
              !status);
        timer_seen = wait == &waits[0];
        if (!timer_seen) {
            CHECK(wait == &waits[1] && !event.changes);
            CHECK(!gb_clock_queue_begin(q, &waits[1], nullptr, 0, 0));
        }
    }
    CHECK(timer_seen && event.changes == GB_CLOCK_DEADLINE && event.realtime >= due);
    if (waits[1].queue)
        CHECK(!gb_clock_queue_cancel(q, &waits[1]));
    cq_quiesce(r, q);
    cq_fixed_realtime = 0;
    due = cq_realtime() + 20'000'000;
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, due));
    event = cq_take(r, q, &waits[0], 0);
    CHECK(event.changes == GB_CLOCK_DEADLINE && event.realtime >= due);
    cq_quiesce(r, q);

    cq_fail_watches = 2;
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation,
                                cq_realtime() + 30'000'000) &&
          !gb_clock_queue_progress(q) && cq_fail_watches == 1);
    CHECK(!gb_clock_queue_begin(q, &waits[1], nullptr, 0, 0));
    event = cq_take(r, q, &waits[1], 0);
    CHECK(!event.changes);
    event = cq_take(r, q, &waits[0], 0);
    CHECK(event.changes == GB_CLOCK_DEADLINE && !cq_fail_watches);
    cq_quiesce(r, q);

    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, UINT64_MAX) &&
          !gb_clock_queue_progress(q) && gb_reactor_flush(r) >= 0 && cq_last_watch);
    CHECK(!gb_clock_queue_cancel(q, &waits[0]) && !gb_clock_queue_progress(q) && cq_last_cancel);
    struct gb_io_event history[2];
    size_t total = 0;
    uint64_t end = test_deadline();
    while (total < 2) {
        size_t count;
        CHECK(test_now() < end && !gb_reactor_poll(r, history + total, 2 - total, end, &count));
        total += count;
    }
    unsigned control = history[0].ticket == cq_last_cancel ? 0u : 1u;
    CHECK(history[control].ticket == cq_last_cancel &&
          history[1 - control].ticket == cq_last_watch && !gb_event_dispatch(&history[control]));
    CHECK(!gb_clock_queue_begin(q, &waits[1], nullptr, 0, 0) &&
          !gb_event_dispatch(&history[1 - control]));
    event = cq_take(r, q, &waits[1], 0);
    CHECK(!event.changes);
    cq_quiesce(r, q);

    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, first.generation, UINT64_MAX) &&
          !gb_clock_queue_progress(q) && gb_reactor_flush(r) >= 0);
    cq_fail_cancels = 2;
    CHECK(!gb_clock_queue_stop(q));
    event = cq_take(r, q, &waits[0], -ECANCELED);
    CHECK(!event.generation && !event.realtime &&
          gb_clock_queue_begin(q, &waits[0], nullptr, 0, 0) == -ESHUTDOWN);
    cq_quiesce(r, q);
    CHECK(!cq_fail_cancels && !gb_clock_queue_destroy(&q));

    cq_fail_sample = true;
    CHECK(!gb_clock_queue_begin(other, &waits[0], nullptr, 0, 0));
    event = cq_take(r, other, &waits[0], -EIO);
    CHECK(!event.generation && gb_clock_queue_begin(other, &waits[0], nullptr, 0, 0) == -EIO);
    cq_quiesce(r, other);
    CHECK(!gb_clock_queue_destroy(&other));
    __real_free(waits);
    CHECK(!gb_reactor_destroy(&r));
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("clock queue: 4096 shared observations, ordered deadlines, exact waiter ownership, "
         "local progress under I/O pressure, reordered cancellation history, failure/stop results, "
         "quota boundaries and complete retirement passed");
}

/* ========================================================================== *
 * 13. clock_step_test (isolated VM privileged mode)                          *
 * ========================================================================== */

static void cs_isolated_vm(int argc, char **argv)
{
    CHECK(argc == 2 && !strcmp(argv[1], "--isolated-vm-clock-steps") && !geteuid());
    struct utsname system;
    CHECK(!uname(&system) && !strncmp(system.release, "6.18.", 5));
    int fd = open("/sys/class/dmi/id/product_serial", O_RDONLY | O_CLOEXEC);
    char serial[64] = {};
    CHECK(fd >= 0 && read(fd, serial, sizeof(serial) - 1) > 0 && !close(fd) &&
          !strcmp(serial, "gaybar-kernel-qualification\n"));
}

static void cs_step(time_t seconds)
{
    struct timespec now;
    CHECK(!clock_gettime(CLOCK_REALTIME, &now));
    now.tv_sec += seconds;
    CHECK(!clock_settime(CLOCK_REALTIME, &now));
}

static void cs_readable(struct gb_reactor *r, gb_source source, struct gb_clock_monitor *m)
{
    gb_ticket ticket;
    CHECK(!gb_reactor_watch(r, 17, source, POLLIN, false, m, &ticket));
    struct gb_io_event event;
    size_t count;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_reactor_poll(r, &event, 1, end, &count));
        if (!count)
            continue;
        if (event.ticket == ticket)
            break;
        CHECK(!gb_event_dispatch(&event));
    }
    CHECK(event.result == POLLIN && !event.flags && !gb_reactor_retire(r, 17, ticket));
}

static struct gb_clock_observation cs_queue_next(struct gb_reactor *r, struct gb_clock_queue *q)
{
    struct gb_clock_observation observation;
    struct gb_clock_wait *wait;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_clock_queue_progress(q));
        int status;
        int got = gb_clock_queue_next(q, &wait, &observation, &status);
        CHECK(got >= 0);
        if (got) {
            CHECK(!status && !wait->queue);
            return observation;
        }
        uint64_t wake;
        CHECK(!gb_clock_queue_wait_deadline(q, end, &wake));
        struct gb_io_event events[8];
        size_t count;
        CHECK(!gb_reactor_poll(r, events, 8, wake, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static void cs_raw_readable(int fd)
{
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
}

static int run_clock_step(int argc, char **argv)
{
    cs_isolated_vm(argc, argv);
    struct timespec original, boot_start;
    CHECK(!clock_gettime(CLOCK_REALTIME, &original) && !clock_gettime(CLOCK_BOOTTIME, &boot_start));
    struct gb_clock_monitor m = {};
    CHECK(!gb_clock_monitor_open(&m));
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    gb_source source;
    CHECK(!gb_reactor_source_duplicate(r, 17, m.fd, &source));
    struct gb_clock_observation before, after;
    CHECK(!gb_clock_monitor_observe(&m, &before));
    struct gb_clock_queue *q;
    struct gb_clock_wait waits[2] = {};
    CHECK(!gb_clock_queue_create(&q, r, 18, 4096) &&
          !gb_clock_queue_begin(q, &waits[0], nullptr, 0, 0));
    struct gb_clock_observation shared = cs_queue_next(r, q);
    CHECK(!gb_clock_queue_begin(q, &waits[0], nullptr, shared.generation, UINT64_MAX) &&
          !gb_clock_queue_begin(q, &waits[1], nullptr, shared.generation, INT64_MAX) &&
          !gb_clock_queue_progress(q));
    cs_step(3);
    cs_readable(r, source, &m);
    CHECK(gb_clock_monitor_next(&m, &after) == 1 && after.changes == GB_CLOCK_CHANGED &&
          after.generation > before.generation &&
          after.realtime >= before.realtime + 3'000'000'000);
    struct gb_clock_observation changed[2] = {cs_queue_next(r, q), cs_queue_next(r, q)};
    CHECK(changed[0].changes == GB_CLOCK_CHANGED && changed[1].changes == GB_CLOCK_CHANGED &&
          changed[0].generation > shared.generation &&
          changed[0].generation == changed[1].generation &&
          changed[0].realtime == changed[1].realtime && !waits[0].queue && !waits[1].queue &&
          gb_clock_queue_idle(q) && !gb_clock_queue_destroy(&q));
    uint64_t deadline = after.realtime + 60'000'000'000;
    CHECK(!gb_clock_monitor_arm(&m, deadline));
    before = after;
    cs_step(-6);
    cs_readable(r, source, &m);
    CHECK(gb_clock_monitor_next(&m, &after) == 1 && after.changes == GB_CLOCK_CHANGED &&
          after.generation > before.generation && after.realtime < before.realtime);
    CHECK(!gb_clock_monitor_arm(&m, deadline));
    struct itimerspec remaining;
    CHECK(!timerfd_gettime(m.fd, &remaining) && remaining.it_value.tv_sec >= 60);

    int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(fd >= 0);
    struct timespec now;
    CHECK(!clock_gettime(CLOCK_REALTIME, &now));
    struct itimerspec setting = {.it_value = {now.tv_sec + 120, now.tv_nsec}};
    int flags = TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET;
    CHECK(!timerfd_settime(fd, flags, &setting, nullptr));
    cs_step(1);
    cs_raw_readable(fd);
    setting.it_value.tv_sec += 60;
    CHECK(timerfd_settime(fd, flags, &setting, nullptr) == -1 && errno == ECANCELED);
    CHECK(!timerfd_gettime(fd, &remaining) && remaining.it_value.tv_sec >= 170);
    uint64_t count;
    CHECK(read(fd, &count, sizeof(count)) == -1 && errno == EAGAIN);
    setting = (struct itimerspec){};
    CHECK(!timerfd_settime(fd, flags, &setting, nullptr));
    cs_step(-1);
    cs_raw_readable(fd);
    CHECK(!timerfd_settime(fd, flags, &setting, nullptr));
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(!poll(&p, 1, 0));
    CHECK(read(fd, &count, sizeof(count)) == -1 && errno == ECANCELED);
    CHECK(read(fd, &count, sizeof(count)) == -1 && errno == EAGAIN && !close(fd));

    CHECK(!gb_reactor_source_release(r, 17, source) && !gb_clock_monitor_close(&m) &&
          !gb_reactor_destroy(&r));
    struct timespec boot_end;
    CHECK(!clock_gettime(CLOCK_BOOTTIME, &boot_end));
    original.tv_sec += boot_end.tv_sec - boot_start.tv_sec;
    original.tv_nsec += boot_end.tv_nsec - boot_start.tv_nsec;
    if (original.tv_nsec < 0) {
        --original.tv_sec;
        original.tv_nsec += 1'000'000'000;
    } else if (original.tv_nsec >= 1'000'000'000) {
        ++original.tv_sec;
        original.tv_nsec -= 1'000'000'000;
    }
    CHECK(!clock_settime(CLOCK_REALTIME, &original));
    puts("isolated Linux clock steps: disarmed change notifications, forward/backward "
         "invalidation, same-target rearm, committed ECANCELED, disarm/read cancellation and "
         "clock restoration passed");
    return 0;
}

/* ========================================================================== *
 * 14. service_clock_test                                                     *
 * ========================================================================== */

static void sclk_progress(struct gb_reactor *r, struct gb_services *s, uint64_t end)
{
    CHECK(test_now() < end && !gb_services_progress(s));
    uint64_t wake;
    CHECK(!gb_services_wait_deadline(s, end, &wake));
    struct gb_io_event events[16];
    size_t count;
    CHECK(!gb_reactor_poll(r, events, 16, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_service_result sclk_next(struct gb_reactor *r, struct gb_services *s)
{
    struct gb_service_result result;
    uint64_t end = test_deadline();
    int n;
    for (;;) {
        CHECK(!gb_services_progress(s));
        n = gb_services_next(s, &result);
        CHECK(n >= 0);
        if (n)
            break;
        sclk_progress(r, s, end);
    }
    CHECK(!gb_services_validate_result(s, &result));
    return result;
}

static void run_service_clock(void)
{
    struct gb_reactor *r;
    struct gb_services *s;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic) && !gb_services_create(&s, r));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1000);
    enum { COUNT = 32 };
    gb_capability caps[COUNT];
    uint64_t source = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        uint64_t owner = i % 2 ? 222 : 111;
        CHECK(!gb_services_grant_clock(s, owner, &epochs, 65536, &caps[i]));
        struct gb_service_grant grant;
        CHECK(!gb_services_describe(s, owner, caps[i], &grant) && grant.kind == GB_CAP_CLOCK &&
              grant.active && grant.source && grant.result_limit == GB_CLOCK_OBSERVATION_BYTES);
        if (!i)
            source = grant.source;
        CHECK(grant.source == source);
    }
    CHECK(gb_services_clock(s, 222, caps[0], 1, source, 0, UINT64_MAX) == -EPERM);
    CHECK(gb_services_clock(s, 111, caps[0], 1, source + 1, 0, UINT64_MAX) == -ESTALE);
    CHECK(gb_services_clock(s, 111, caps[0], 1, source, 0, UINT64_MAX) == -ESTALE);
    for (unsigned i = 0; i < COUNT; ++i)
        CHECK(!gb_services_clock(s, i % 2 ? 222 : 111, caps[i], 2, source, 0, UINT64_MAX));
    CHECK(!gb_services_progress(s));
    bool seen[COUNT] = {};
    struct gb_clock_observation first = {};
    for (unsigned i = 0; i < COUNT; ++i) {
        struct gb_service_result event;
        CHECK(gb_services_next(s, &event) == 1 && event.kind == GB_CAP_CLOCK && !event.status &&
              event.operation == 2 && event.source_id == source &&
              event.bytes.length == GB_CLOCK_OBSERVATION_BYTES);
        unsigned index = 0;
        while (index < COUNT && caps[index] != event.capability)
            ++index;
        CHECK(index < COUNT && !seen[index] && event.owner == (index % 2 ? 222u : 111u));
        seen[index] = true;
        struct gb_clock_observation observation;
        CHECK(!gb_clock_observation_read(&observation, event.bytes) &&
              event.observed_ns == observation.monotonic_after && !observation.changes);
        if (!i)
            first = observation;
        CHECK(observation.realtime == first.realtime &&
              observation.generation == first.generation &&
              observation.monotonic_before == first.monotonic_before &&
              observation.monotonic_after == first.monotonic_after &&
              observation.boottime == first.boottime);
        CHECK(!gb_services_ack(s, event.owner, event.capability, event.operation));
    }
    uint64_t deadline = first.realtime + 10'000'000;
    CHECK(!gb_services_clock(s, 111, caps[0], 3, source, first.generation, deadline));
    struct gb_service_result event = sclk_next(r, s);
    struct gb_clock_observation observation;
    CHECK(!event.status && event.capability == caps[0] &&
          !gb_clock_observation_read(&observation, event.bytes) &&
          observation.changes == GB_CLOCK_DEADLINE && observation.realtime >= deadline);
    uint8_t held[GB_CLOCK_OBSERVATION_BYTES];
    memcpy(held, event.bytes.data, sizeof(held));
    CHECK(!gb_services_defer(s, 111, caps[0], 3));
    struct gb_service_owner_lease lease = {};
    CHECK(!gb_services_owner_borrow(s, 111, &lease));
    uint32_t resumed;
    bool pending;
    CHECK(!gb_services_resume(&lease, 1, &resumed, &pending) && resumed == 1 && !pending);
    event = sclk_next(r, s);
    CHECK(!memcmp(held, event.bytes.data, sizeof(held)) && !gb_services_ack(s, 111, caps[0], 3));

    CHECK(!gb_services_clock(s, 111, caps[0], 4, source, observation.generation, UINT64_MAX) &&
          !gb_services_progress(s) && gb_reactor_flush(r) >= 0);
    CHECK(!gb_services_revoke_owner(s, 111));
    CHECK(gb_services_clock(s, 111, caps[0], 5, source, 0, 0) == -ESHUTDOWN);
    event = sclk_next(r, s);
    CHECK(event.capability == caps[0] && event.operation == 4 && event.status == -ECANCELED &&
          !event.bytes.length && event.source_id == source);
    CHECK(!gb_services_ack(s, 111, caps[0], 4) && !gb_services_owner_release(&lease));
    CHECK(!gb_services_clock(s, 222, caps[1], 3, source, 0, 0));
    event = sclk_next(r, s);
    CHECK(!event.status && event.capability == caps[1] &&
          !gb_clock_observation_read(&observation, event.bytes));
    CHECK(!gb_services_revoke_owner(s, 222));
    CHECK(!gb_clock_observation_read(&observation, event.bytes) &&
          !gb_services_ack(s, 222, caps[1], 3));

    char tz_dir[] = "/tmp/gaybar-clock-ambient-XXXXXX";
    CHECK(mkdtemp(tz_dir));
    char tz_link[512], tz_tmp[512], locale_file[512], locale_tmp[512];
    CHECK(snprintf(tz_link, sizeof(tz_link), "%s/localtime", tz_dir) > 0 &&
          snprintf(tz_tmp, sizeof(tz_tmp), "%s/localtime.next", tz_dir) > 0 &&
          snprintf(locale_file, sizeof(locale_file), "%s/locale.conf", tz_dir) > 0 &&
          snprintf(locale_tmp, sizeof(locale_tmp), "%s/locale.conf.next", tz_dir) > 0);
    CHECK(symlink("/usr/share/zoneinfo/America/Chicago", tz_link) == 0);
    int lfd = open(locale_file, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(lfd >= 0 && dprintf(lfd, "LANG=fr_FR.UTF-8\n") > 0 && close(lfd) == 0);
    CHECK(!gb_services_clock_set_paths(s, &epochs, 65536, tz_link, locale_file));

    gb_capability fmt_cap = 0;
    CHECK(!gb_services_grant_clock_formatted(
        s, 333, &epochs, 65536, GB_CLOCK_FORMAT_TIMEZONE | GB_CLOCK_FORMAT_LOCALE, &fmt_cap));
    struct gb_service_grant fmt_grant;
    CHECK(!gb_services_describe(s, 333, fmt_cap, &fmt_grant) && fmt_grant.kind == GB_CAP_CLOCK &&
          fmt_grant.result_limit == GB_CLOCK_FORMATTED_MAX_BYTES);

    CHECK(!gb_services_clock(s, 333, fmt_cap, 1, source, 0, UINT64_MAX));
    event = sclk_next(r, s);
    struct gb_bytes tz_bytes = {}, loc_bytes = {};
    CHECK(!event.status && event.capability == fmt_cap &&
          !gb_clock_formatted_read(event.bytes, &observation, &tz_bytes, &loc_bytes));
    CHECK(tz_bytes.length == strlen("America/Chicago") &&
          !memcmp(tz_bytes.data, "America/Chicago", tz_bytes.length));
    CHECK(loc_bytes.length == strlen("fr-FR") &&
          !memcmp(loc_bytes.data, "fr-FR", loc_bytes.length));
    uint64_t gen_before = observation.generation;
    CHECK(!gb_services_ack(s, 333, fmt_cap, 1));

    CHECK(!gb_services_clock(s, 333, fmt_cap, 2, source, gen_before, UINT64_MAX));
    CHECK(!gb_services_progress(s) && gb_reactor_flush(r) >= 0);
    CHECK(symlink("/nix/store/0000-tzdata/share/zoneinfo/Asia/Tokyo", tz_tmp) == 0 &&
          rename(tz_tmp, tz_link) == 0);
    event = sclk_next(r, s);
    CHECK(!event.status && event.capability == fmt_cap &&
          !gb_clock_formatted_read(event.bytes, &observation, &tz_bytes, &loc_bytes) &&
          observation.changes == GB_CLOCK_CHANGED && observation.generation > gen_before);
    CHECK(tz_bytes.length == strlen("Asia/Tokyo") &&
          !memcmp(tz_bytes.data, "Asia/Tokyo", tz_bytes.length));
    gen_before = observation.generation;
    CHECK(!gb_services_ack(s, 333, fmt_cap, 2));

    CHECK(!gb_services_clock(s, 333, fmt_cap, 3, source, gen_before, UINT64_MAX));
    CHECK(!gb_services_progress(s) && gb_reactor_flush(r) >= 0);
    lfd = open(locale_tmp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(lfd >= 0 && dprintf(lfd, "LC_TIME=ja_JP.UTF-8\n") > 0 && close(lfd) == 0 &&
          rename(locale_tmp, locale_file) == 0);
    event = sclk_next(r, s);
    CHECK(!event.status && event.capability == fmt_cap &&
          !gb_clock_formatted_read(event.bytes, &observation, &tz_bytes, &loc_bytes) &&
          observation.changes == GB_CLOCK_CHANGED && observation.generation > gen_before);
    CHECK(loc_bytes.length == strlen("ja-JP") &&
          !memcmp(loc_bytes.data, "ja-JP", loc_bytes.length));
    CHECK(!gb_services_ack(s, 333, fmt_cap, 3) && !gb_services_revoke_owner(s, 333));
    CHECK(unlink(tz_link) == 0 && unlink(locale_file) == 0 && rmdir(tz_dir) == 0);

    uint64_t end = test_deadline();
    for (;;) {
        CHECK(!gb_services_progress(s));
        struct gb_service_stats stats;
        CHECK(!gb_services_stats(s, &stats) && !stats.ready);
        if (!stats.capabilities && !stats.operations && !stats.clock_pending)
            break;
        sclk_progress(r, s, end);
    }
    CHECK(!gb_services_destroy(&s) && !gb_reactor_destroy(&r));
    puts("clock capabilities: shared batch/source identity, owner and source authority, consumed "
         "operation IDs, realtime deadlines, deferred results, revocation isolation, retained "
         "bytes and shared-monitor retirement passed");
}

/* ========================================================================== *
 * 15. pacing_test                                                            *
 * ========================================================================== */

static void pac_settle(struct gb_pacing *r)
{
    for (unsigned i = 0;; ++i) {
        CHECK(i < 10000);
        int n = gb_pacing_progress(r, 1);
        CHECK(n >= 0);
        if (!n)
            return;
    }
}

static struct gb_pacing_capture pac_capture(struct gb_pacing_binding *b)
{
    struct gb_pacing_capture v;
    CHECK(!gb_pacing_capture(b, &v));
    return v;
}

static void pac_no_grant(struct gb_pacing *r)
{
    struct gb_pacing_request *q = (void *)(uintptr_t)1;
    struct gb_pacing_grant value = {.sequence = 99};
    CHECK(!gb_pacing_next(r, UINT32_MAX, &q, &value) && q == (void *)(uintptr_t)1 &&
          value.sequence == 99);
}

static struct gb_pacing_grant pac_take(struct gb_pacing *r, struct gb_pacing_request *expected)
{
    struct gb_pacing_request *q;
    struct gb_pacing_grant grant;
    CHECK(gb_pacing_next(r, UINT32_MAX, &q, &grant) == 1 && q == expected && !q->source &&
          !q->registry);
    return grant;
}

static void pac_basic(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source s = {}, other = {};
    struct gb_pacing_output a = {}, b = {};
    struct gb_pacing_binding sa = {}, sb = {}, oa = {};
    struct gb_pacing_request q = {.owner = &q}, another = {};
    CHECK(!gb_pacing_init(&r, 77) && !gb_pacing_source_init(&s, &r) &&
          !gb_pacing_source_init(&other, &r) && !gb_pacing_output_init(&a, &r) &&
          !gb_pacing_output_init(&b, &r) && !gb_pacing_bind(&sa, &s, &a) &&
          !gb_pacing_bind(&sb, &s, &b) && !gb_pacing_bind(&oa, &other, &a));
    CHECK(gb_pacing_finish(&r) == -EBUSY);
    struct gb_pacing_capture old = pac_capture(&sa), wrong = old;
    wrong.model.source = other.identity;
    CHECK(gb_pacing_acknowledge(&sa, wrong) == -ESTALE && !sa.acknowledged);
    wrong = old;
    ++wrong.model.epoch;
    CHECK(gb_pacing_acknowledge(&sa, wrong) == -ESTALE && !sa.acknowledged);
    CHECK(gb_pacing_acknowledge(&sb, old) == -ESTALE && !sb.acknowledged);
    CHECK(!gb_pacing_acknowledge(&sa, old) && !gb_pacing_acknowledge(&sb, pac_capture(&sb)) &&
          !gb_pacing_acknowledge(&oa, pac_capture(&oa)));
    CHECK(!gb_pacing_unbind(&sa) && !gb_pacing_bind(&sa, &s, &a));
    CHECK(gb_pacing_acknowledge(&sa, old) == -ESTALE && !sa.acknowledged);
    old = pac_capture(&sa);
    CHECK(!gb_pacing_acknowledge(&sa, old));
    CHECK(!gb_pacing_output_update(&a, 1, true) && !gb_pacing_output_update(&b, 1, true));
    CHECK(!gb_pacing_begin(&s, &q));
    struct gb_pacing_request copied = q;
    CHECK(gb_pacing_cancel(&copied) == -ESTALE && q.source == &s);
    CHECK(gb_pacing_progress(&r, 1) == 1);
    struct gb_pacing_grant grant = pac_take(&r, &q);
    CHECK(!grant.status && grant.sequence && grant.model.source == s.identity && q.owner == &q);
    CHECK(!gb_pacing_begin(&s, &q) && gb_pacing_begin(&s, &another) == -EBUSY);
    pac_settle(&r);
    pac_no_grant(&r);
    struct gb_pacing_output *probe;
    CHECK(gb_pacing_probe(&r, 10, &probe) == 1 && (probe == &a || probe == &b));
    CHECK(gb_pacing_probe_validate(probe) == 1);
    uint64_t order = r.order;
    CHECK(!gb_pacing_output_update(probe, probe->frame, true) && r.order == order);
    pac_settle(&r);
    pac_no_grant(&r);
    CHECK(!gb_pacing_output_update(&b, 2, true));
    pac_settle(&r);
    grant = pac_take(&r, &q);
    CHECK(!grant.status && grant.output == b.identity && grant.frame == 2);
    CHECK(!gb_pacing_begin(&other, &another));
    pac_settle(&r);
    CHECK(!pac_take(&r, &another).status);

    CHECK(!gb_pacing_output_update(&a, 2, true) && !gb_pacing_begin(&s, &q));
    pac_settle(&r);
    struct gb_pacing_source *batch[] = {&s, &other};
    CHECK(!gb_pacing_publish(&r, batch, 2));
    pac_no_grant(&r);
    CHECK(gb_pacing_acknowledge(&sa, old) == -ESTALE);
    CHECK(!gb_pacing_acknowledge(&sa, pac_capture(&sa)));
    CHECK(!pac_take(&r, &q).status);
    CHECK(!gb_pacing_begin(&s, &q));
    pac_settle(&r);
    CHECK(!gb_pacing_cancel(&q));
    CHECK(!gb_pacing_probe_validate(&a) && !gb_pacing_probe_validate(&b));
    while (gb_pacing_probe(&r, 10, &probe))
        CHECK(false);
    pac_settle(&r);
    pac_no_grant(&r);

    CHECK(!gb_pacing_begin(&s, &q) && !gb_pacing_source_close(&s));
    CHECK(gb_pacing_begin(&s, &another) == -ESHUTDOWN &&
          gb_pacing_acknowledge(&sa, pac_capture(&sa)) == -ESHUTDOWN);
    CHECK(pac_take(&r, &q).status == -ESHUTDOWN);
    uint64_t before = other.version, before_order = r.order;
    struct gb_pacing_source *invalid[] = {&other, &s};
    CHECK(gb_pacing_publish(&r, invalid, 2) == -ESHUTDOWN && other.version == before &&
          r.order == before_order);
    CHECK(!gb_pacing_output_close(&a) && gb_pacing_output_update(&a, 3, true) == -ESHUTDOWN);
    CHECK(gb_pacing_source_finish(&s) == -EBUSY && gb_pacing_output_finish(&a) == -EBUSY);
    CHECK(!gb_pacing_unbind(&sa) && !gb_pacing_unbind(&sb) && !gb_pacing_unbind(&oa));
    CHECK(!gb_pacing_source_finish(&s) && !gb_pacing_source_close(&other) &&
          !gb_pacing_source_finish(&other));
    CHECK(!gb_pacing_output_finish(&a) && !gb_pacing_output_close(&b) &&
          !gb_pacing_output_finish(&b));
    CHECK(!gb_pacing_finish(&r));
}

static void pac_detach_during_walk(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source s = {};
    struct gb_pacing_output outputs[64] = {};
    struct gb_pacing_binding *bindings[64];
    struct gb_pacing_request q = {};
    CHECK(!gb_pacing_init(&r, 78) && !gb_pacing_source_init(&s, &r));
    for (unsigned i = 0; i < 64; ++i) {
        bindings[i] = calloc(1, sizeof(*bindings[i]));
        CHECK(bindings[i] && !gb_pacing_output_init(&outputs[i], &r) &&
              !gb_pacing_bind(bindings[i], &s, &outputs[i]) &&
              !gb_pacing_acknowledge(bindings[i], pac_capture(bindings[i])) &&
              !gb_pacing_output_update(&outputs[i], 1, true));
    }
    pac_settle(&r);
    CHECK(!gb_pacing_begin(&s, &q) && !pac_take(&r, &q).status && !gb_pacing_begin(&s, &q));
    for (unsigned i = 0; i < 64; i += 2) {
        CHECK(!gb_pacing_unbind(bindings[i]));
        free(bindings[i]);
        bindings[i] = nullptr;
    }
    CHECK(gb_pacing_progress(&r, 1) == 1);
    for (unsigned i = 1; i < 64; i += 2) {
        CHECK(!gb_pacing_unbind(bindings[i]));
        free(bindings[i]);
        bindings[i] = nullptr;
    }
    pac_settle(&r);
    pac_no_grant(&r);
    struct gb_pacing_output *o = nullptr;
    CHECK(!gb_pacing_probe(&r, 100, &o) && !o);
    pac_settle(&r);
    CHECK(!gb_pacing_cancel(&q) && !gb_pacing_source_close(&s) && !gb_pacing_source_finish(&s));
    for (unsigned i = 0; i < 64; ++i)
        CHECK(!gb_pacing_output_close(&outputs[i]) && !gb_pacing_output_finish(&outputs[i]));
    CHECK(!gb_pacing_finish(&r));
}

static void pac_detached_probe_candidate(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source sources[2] = {};
    struct gb_pacing_output o = {};
    struct gb_pacing_request requests[2] = {};
    struct gb_pacing_binding *bindings[2];
    CHECK(!gb_pacing_init(&r, 81) && !gb_pacing_output_init(&o, &r));
    for (unsigned i = 0; i < 2; ++i) {
        bindings[i] = calloc(1, sizeof(*bindings[i]));
        CHECK(bindings[i] && !gb_pacing_source_init(&sources[i], &r) &&
              !gb_pacing_bind(bindings[i], &sources[i], &o) &&
              !gb_pacing_acknowledge(bindings[i], pac_capture(bindings[i])));
    }
    CHECK(!gb_pacing_output_update(&o, 1, true));
    pac_settle(&r);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!gb_pacing_begin(&sources[i], &requests[i]));
        CHECK(!pac_take(&r, &requests[i]).status);
    }
    CHECK(!gb_pacing_begin(&sources[1], &requests[1]) && gb_pacing_progress(&r, 1) == 1);
    CHECK(o.probe_candidate == bindings[1] && o.first == bindings[1] && !o.work_queued);
    CHECK(!gb_pacing_unbind(bindings[1]));
    free(bindings[1]);
    CHECK(!gb_pacing_begin(&sources[0], &requests[0]));
    pac_settle(&r);
    struct gb_pacing_output *probe;
    CHECK(gb_pacing_probe(&r, 10, &probe) == 1 && probe == &o);
    CHECK(!gb_pacing_unbind(bindings[0]));
    free(bindings[0]);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_pacing_cancel(&requests[i]) && !gb_pacing_source_close(&sources[i]) &&
              !gb_pacing_source_finish(&sources[i]));
    CHECK(!gb_pacing_output_close(&o) && !gb_pacing_output_finish(&o) && !gb_pacing_finish(&r));
}

enum { PAC_SOURCES = 8, PAC_OUTPUTS = 5 };
static uint64_t pac_random_state = 0xc123458f;

static uint32_t pac_random_value(void)
{
    pac_random_state ^= pac_random_state << 13;
    pac_random_state ^= pac_random_state >> 7;
    pac_random_state ^= pac_random_state << 17;
    return (uint32_t)pac_random_state;
}

static void pac_histories(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source sources[PAC_SOURCES] = {};
    struct gb_pacing_output outputs[PAC_OUTPUTS] = {};
    struct gb_pacing_binding bindings[PAC_SOURCES][PAC_OUTPUTS] = {};
    struct gb_pacing_request requests[PAC_SOURCES] = {};
    uint64_t versions[PAC_SOURCES], identities[PAC_SOURCES], consumed[PAC_SOURCES],
        frames[PAC_OUTPUTS] = {}, hints[PAC_OUTPUTS] = {},
        acknowledged[PAC_SOURCES][PAC_OUTPUTS] = {}, binding_ids[PAC_SOURCES][PAC_OUTPUTS] = {},
        order = 0;
    bool waiting[PAC_SOURCES] = {}, available[PAC_OUTPUTS] = {}, notified[PAC_OUTPUTS] = {};
    CHECK(!gb_pacing_init(&r, 79));
    for (unsigned s = 0; s < PAC_SOURCES; ++s) {
        CHECK(!gb_pacing_source_init(&sources[s], &r));
        versions[s] = identities[s] = consumed[s] = ++order;
    }
    for (unsigned o = 0; o < PAC_OUTPUTS; ++o) {
        CHECK(!gb_pacing_output_init(&outputs[o], &r));
        ++order;
        for (unsigned s = 0; s < PAC_SOURCES; ++s) {
            CHECK(!gb_pacing_bind(&bindings[s][o], &sources[s], &outputs[o]));
            binding_ids[s][o] = ++order;
        }
    }
    for (unsigned step = 0; step < 10000; ++step) {
        unsigned s = pac_random_value() % PAC_SOURCES, o = pac_random_value() % PAC_OUTPUTS;
        switch (pac_random_value() % 7) {
        case 0: {
            uint64_t frame = frames[o] + (pac_random_value() & 1);
            bool ready = pac_random_value() & 1;
            CHECK(!gb_pacing_output_update(&outputs[o], frame, ready));
            if (frame != frames[o])
                hints[o] = ++order;
            if (frame != frames[o] || ready != available[o])
                notified[o] = false;
            frames[o] = frame;
            available[o] = ready;
            break;
        }
        case 1: {
            struct gb_pacing_source *batch[] = {&sources[s]};
            CHECK(!gb_pacing_publish(&r, batch, 1));
            versions[s] = ++order;
            break;
        }
        case 2:
            CHECK(!gb_pacing_acknowledge(
                &bindings[s][o],
                (struct gb_pacing_capture){{79, identities[s], versions[s]}, binding_ids[s][o]}));
            acknowledged[s][o] = versions[s];
            break;
        case 3:
            if (!waiting[s]) {
                CHECK(!gb_pacing_begin(&sources[s], &requests[s]));
                waiting[s] = true;
            }
            break;
        case 4:
            CHECK(!gb_pacing_cancel(&requests[s]));
            waiting[s] = false;
            break;
        case 5:
            CHECK(!gb_pacing_output_retry(&outputs[o]));
            notified[o] = false;
            break;
        default: {
            int needed = gb_pacing_probe_validate(&outputs[o]);
            CHECK(needed >= 0 && (!needed || notified[o]));
            if (!needed)
                notified[o] = false;
            break;
        }
        }
        bool quiescent = step % 64 == 63;
        if (quiescent)
            pac_settle(&r);
        else
            CHECK(gb_pacing_progress(&r, 1) >= 0);
        for (unsigned n = 0;; ++n) {
            CHECK(n < 100);
            bool any = false;
            for (unsigned i = 0; i < PAC_SOURCES; ++i)
                for (unsigned j = 0; j < PAC_OUTPUTS; ++j)
                    any |= waiting[i] && available[j] && acknowledged[i][j] == versions[i] &&
                           hints[j] > consumed[i];
            struct gb_pacing_request *q;
            struct gb_pacing_grant g;
            int got = gb_pacing_next(&r, quiescent ? 100u : 1u, &q, &g);
            CHECK(got >= 0 && (!got || any));
            if (quiescent)
                CHECK((got != 0) == any);
            if (!got)
                break;
            unsigned i = (unsigned)(q - requests), j = 0;
            CHECK(i < PAC_SOURCES && waiting[i] && !g.status && g.model.epoch == 79 &&
                  g.model.source == identities[i] && g.model.version == versions[i]);
            while (j < PAC_OUTPUTS && outputs[j].identity != g.output)
                ++j;
            CHECK(j < PAC_OUTPUTS && available[j] && acknowledged[i][j] == versions[i] &&
                  hints[j] > consumed[i] && g.frame == frames[j] && g.sequence == ++order);
            consumed[i] = order;
            waiting[i] = false;
            if (!quiescent)
                break;
        }
        struct gb_pacing_output *probe;
        while (gb_pacing_probe(&r, 100, &probe) == 1) {
            unsigned j = (unsigned)(probe - outputs);
            CHECK(j < PAC_OUTPUTS && !notified[j]);
            bool needed = false;
            for (unsigned i = 0; i < PAC_SOURCES; ++i)
                needed |= waiting[i] && available[j] && acknowledged[i][j] == versions[i] &&
                          hints[j] <= consumed[i];
            CHECK(needed);
            notified[j] = true;
        }
        CHECK(r.order == order);
    }
    for (unsigned s = 0; s < PAC_SOURCES; ++s) {
        CHECK(!gb_pacing_cancel(&requests[s]));
        for (unsigned o = 0; o < PAC_OUTPUTS; ++o)
            CHECK(!gb_pacing_unbind(&bindings[s][o]));
        CHECK(!gb_pacing_source_close(&sources[s]) && !gb_pacing_source_finish(&sources[s]));
    }
    for (unsigned o = 0; o < PAC_OUTPUTS; ++o)
        CHECK(!gb_pacing_output_close(&outputs[o]) && !gb_pacing_output_finish(&outputs[o]));
    CHECK(!gb_pacing_finish(&r));
}

struct pac_foreign_context {
    struct gb_pacing *registry;
    struct gb_pacing_request *request;
};

static void *pac_foreign(void *context)
{
    const struct pac_foreign_context *c = context;
    for (unsigned i = 0; i < 10000; ++i) {
        struct gb_pacing_grant grant = {.sequence = 999};
        CHECK(gb_pacing_progress(c->registry, 1) == -EXDEV && !gb_pacing_runnable(c->registry) &&
              gb_pacing_cancel(c->request) == -EXDEV &&
              gb_pacing_take(c->request, 1, (struct gb_pacing_version){}, &grant) == -EXDEV &&
              grant.sequence == 999);
    }
    return nullptr;
}

static void pac_exhaustion(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source s = {};
    struct gb_pacing_output o = {};
    struct gb_pacing_binding b = {};
    struct gb_pacing_request q = {};
    CHECK(!gb_pacing_init(&r, 80) && !gb_pacing_source_init(&s, &r) &&
          !gb_pacing_output_init(&o, &r) && !gb_pacing_bind(&b, &s, &o) &&
          !gb_pacing_acknowledge(&b, pac_capture(&b)) && !gb_pacing_output_update(&o, 1, true) &&
          !gb_pacing_begin(&s, &q));
    pac_settle(&r);
    pthread_t thread;
    struct pac_foreign_context context = {&r, &q};
    CHECK(!pthread_create(&thread, nullptr, pac_foreign, &context));
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(!gb_pacing_cancel(&q) && !gb_pacing_begin(&s, &q));
    CHECK(!pthread_join(thread, nullptr));
    pac_settle(&r);
    r.order = UINT64_MAX;
    struct gb_pacing_request *out = nullptr;
    struct gb_pacing_grant grant = {.sequence = 123};
    CHECK(gb_pacing_next(&r, 1, &out, &grant) == -EOVERFLOW && !out && grant.sequence == 123 &&
          q.source == &s);
    CHECK(gb_pacing_output_update(&o, 2, false) == -EOVERFLOW && o.frame == 1 && o.available);
    struct gb_pacing_source *batch[] = {&s};
    uint64_t old = s.version;
    CHECK(gb_pacing_publish(&r, batch, 1) == -EOVERFLOW && s.version == old);
    CHECK(!gb_pacing_cancel(&q) && !gb_pacing_unbind(&b) && !gb_pacing_source_close(&s) &&
          !gb_pacing_source_finish(&s) && !gb_pacing_output_close(&o) &&
          !gb_pacing_output_finish(&o) && !gb_pacing_finish(&r));
}

static void *pac_foreign_change(void *argument)
{
    struct gb_pacing_change *change = argument;
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(gb_pacing_change_finish(change) == -EXDEV);
    return nullptr;
}

static void pac_staged_lifetime(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source a = {}, b = {};
    struct gb_pacing_publication publication = {};
    struct gb_pacing_change change = {}, other = {};
    CHECK(!gb_pacing_init(&r, 83) && !gb_pacing_publication_init(&publication, &r));
    CHECK(gb_pacing_finish(&r) == -EBUSY && gb_pacing_publication_finish(&publication) == -EBUSY);
    CHECK(!gb_pacing_publication_abort(&publication) &&
          !gb_pacing_publication_finish(&publication));
    CHECK(!gb_pacing_source_init(&a, &r) && !gb_pacing_source_init(&b, &r));
    CHECK(!gb_pacing_publication_init(&publication, &r) &&
          !gb_pacing_stage(&a, &publication, &change));
    pthread_t thread;
    CHECK(!pthread_create(&thread, nullptr, pac_foreign_change, &change));
    for (unsigned i = 0; i < 1000; ++i) {
        CHECK(!gb_pacing_publication_abort(&publication) && !gb_pacing_change_finish(&change) &&
              !gb_pacing_publication_finish(&publication));
        CHECK(!gb_pacing_publication_init(&publication, &r) &&
              !gb_pacing_stage(&a, &publication, &change));
    }
    CHECK(!pthread_join(thread, nullptr));
    CHECK(!gb_pacing_publication_abort(&publication) && !gb_pacing_change_finish(&change) &&
          !gb_pacing_publication_finish(&publication));
    r.order = UINT64_MAX - 1;
    uint64_t old_a = a.version, old_b = b.version;
    CHECK(!gb_pacing_publication_init(&publication, &r) &&
          !gb_pacing_stage(&a, &publication, &change));
    CHECK(!gb_pacing_stage(&b, &publication, &other) && other.before == old_b &&
          change.before == old_a && r.order == UINT64_MAX - 1);
    CHECK(!gb_pacing_publication_commit(&publication) &&
          gb_pacing_publication_commit(&publication) == -EALREADY);
    CHECK(!gb_pacing_source_close(&a) && gb_pacing_source_finish(&a) == -EBUSY);
    struct gb_pacing_version version;
    CHECK(!gb_pacing_version(&a, &version) && version.version == UINT64_MAX);
    CHECK(!gb_pacing_change_finish(&change) && !gb_pacing_change_finish(&other) &&
          a.version == UINT64_MAX && b.version == UINT64_MAX &&
          !gb_pacing_publication_finish(&publication));
    CHECK(!gb_pacing_source_finish(&a) && !gb_pacing_source_close(&b) &&
          !gb_pacing_source_finish(&b) && !gb_pacing_finish(&r));
}

static void pac_staged_publications(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source sources[2] = {};
    struct gb_pacing_output output = {};
    struct gb_pacing_binding bindings[2] = {};
    struct gb_pacing_request requests[2] = {};
    struct gb_pacing_publication publication = {};
    struct gb_pacing_change changes[2] = {}, duplicate = {};
    struct gb_pacing_capture old[2];
    CHECK(!gb_pacing_init(&r, 82) && !gb_pacing_output_init(&output, &r));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!gb_pacing_source_init(&sources[i], &r) &&
              !gb_pacing_bind(&bindings[i], &sources[i], &output));
        old[i] = pac_capture(&bindings[i]);
        CHECK(!gb_pacing_acknowledge(&bindings[i], old[i]));
    }
    CHECK(!gb_pacing_output_update(&output, 1, true));
    pac_settle(&r);
    CHECK(!gb_pacing_publication_init(&publication, &r));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!gb_pacing_stage(&sources[i], &publication, &changes[i]));
        CHECK(pac_capture(&bindings[i]).model.version == old[i].model.version);
        CHECK(!gb_pacing_begin(&sources[i], &requests[i]));
    }
    CHECK(gb_pacing_stage(&sources[0], &publication, &duplicate) == -EBUSY && !duplicate.source);
    struct gb_pacing_source *batch[] = {&sources[0], &sources[1]};
    CHECK(gb_pacing_publish(&r, batch, 2) == -EBUSY);
    CHECK(gb_pacing_change_finish(&changes[0]) == -EBUSY);
    CHECK(gb_pacing_publication_finish(&publication) == -EBUSY);
    CHECK(!gb_pacing_publication_commit(&publication));
    pac_no_grant(&r);
    CHECK(gb_pacing_publication_abort(&publication) == -EALREADY);
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_pacing_capture next = pac_capture(&bindings[i]);
        CHECK(next.model.version == publication.version &&
              next.model.version != old[i].model.version);
        CHECK(gb_pacing_acknowledge(&bindings[i], old[i]) == -ESTALE);
        CHECK(!gb_pacing_acknowledge(&bindings[i], next));
        CHECK(pac_take(&r, &requests[i]).model.version == next.model.version);
        CHECK(!gb_pacing_change_finish(&changes[i]));
        CHECK(pac_capture(&bindings[i]).model.version == next.model.version);
    }
    CHECK(!gb_pacing_publication_finish(&publication));
    for (unsigned mode = 0; mode < 2; ++mode) {
        CHECK(!gb_pacing_publication_init(&publication, &r));
        for (unsigned i = 0; i < 2; ++i) {
            old[i] = pac_capture(&bindings[i]);
            CHECK(!gb_pacing_stage(&sources[i], &publication, &changes[i]));
        }
        if (!mode)
            CHECK(!gb_pacing_publication_abort(&publication));
        else {
            CHECK(!gb_pacing_source_close(&sources[0]));
            CHECK(gb_pacing_source_finish(&sources[0]) == -EBUSY);
        }
        CHECK(gb_pacing_publication_commit(&publication) == -ECANCELED);
        for (unsigned i = 0; i < 2; ++i) {
            CHECK(pac_capture(&bindings[i]).model.version == old[i].model.version);
            struct gb_pacing_change copied = changes[i];
            CHECK(gb_pacing_change_finish(&copied) == -ESTALE);
            CHECK(!gb_pacing_change_finish(&changes[i]));
            CHECK(pac_capture(&bindings[i]).model.version == old[i].model.version);
        }
        CHECK(!gb_pacing_publication_finish(&publication));
    }
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_pacing_unbind(&bindings[i]) && !gb_pacing_source_close(&sources[i]) &&
              !gb_pacing_source_finish(&sources[i]));
    CHECK(!gb_pacing_output_close(&output) && !gb_pacing_output_finish(&output) &&
          !gb_pacing_finish(&r));
}

static void pac_inspected_claims(void)
{
    struct gb_pacing r = {};
    struct gb_pacing_source a = {}, b = {};
    struct gb_pacing_output output = {};
    struct gb_pacing_binding ba = {}, bb = {};
    struct gb_pacing_request qa = {}, qb = {};
    CHECK(!gb_pacing_init(&r, 84) && !gb_pacing_source_init(&a, &r) &&
          !gb_pacing_source_init(&b, &r) && !gb_pacing_output_init(&output, &r) &&
          !gb_pacing_bind(&ba, &a, &output) && !gb_pacing_bind(&bb, &b, &output));
    struct gb_pacing_capture old_a = pac_capture(&ba), old_b = pac_capture(&bb);
    CHECK(!gb_pacing_acknowledge(&ba, old_a) && !gb_pacing_acknowledge(&bb, old_b) &&
          !gb_pacing_begin(&a, &qa) && !gb_pacing_begin(&b, &qb));
    struct gb_pacing_grant value = {.sequence = 999};
    CHECK(gb_pacing_take(&qa, 1, old_a.model, &value) == -EINPROGRESS && value.sequence == 999);
    CHECK(!gb_pacing_output_update(&output, 1, true));
    pac_settle(&r);
    uint64_t order = r.order, a_consumed = a.consumed, b_consumed = b.consumed;
    struct gb_pacing_request *first, *second;
    CHECK(gb_pacing_inspect(&r, 1, &first, &value) == 1 && !value.sequence && value.frame == 1);
    CHECK(gb_pacing_inspect(&r, 1, &second, &value) == 1 && first != second && r.order == order &&
          a.consumed == a_consumed && b.consumed == b_consumed);
    struct gb_pacing_request copied = qb;
    value.sequence = 999;
    CHECK(gb_pacing_take(&copied, 1, old_b.model, &value) == -ESTALE && value.sequence == 999);
    struct gb_pacing_source *changed[] = {&a};
    CHECK(!gb_pacing_publish(&r, changed, 1));
    CHECK(gb_pacing_take(&qa, 1, old_a.model, &value) == -ESTALE && value.sequence == 999 &&
          qa.source == &a && a.consumed == a_consumed);
    struct gb_pacing_capture current = pac_capture(&ba);
    CHECK(!gb_pacing_take(&qa, 1, current.model, &value) && value.sequence == 999);
    CHECK(!gb_pacing_acknowledge(&ba, current) &&
          gb_pacing_take(&qa, 1, current.model, &value) == 1 && !qa.source &&
          value.model.version == current.model.version && a.consumed == value.sequence);
    CHECK(gb_pacing_take(&qa, 1, current.model, &value) == -ENOENT);
    CHECK(gb_pacing_take(&qb, 1, old_b.model, &value) == 1 && value.frame == 1);
    CHECK(!gb_pacing_unbind(&ba) && !gb_pacing_unbind(&bb) && !gb_pacing_source_close(&a) &&
          !gb_pacing_source_finish(&a) && !gb_pacing_source_close(&b) &&
          !gb_pacing_source_finish(&b) && !gb_pacing_output_close(&output) &&
          !gb_pacing_output_finish(&output) && !gb_pacing_finish(&r));
}

static void pac_delivery_gates(void)
{
    struct gb_pacing r = {}, foreign_registry = {};
    struct gb_pacing_gate gate = {}, other_gate = {}, foreign_gate = {};
    struct gb_pacing_source a = {}, b = {}, hidden = {};
    struct gb_pacing_output output = {};
    struct gb_pacing_binding ba = {}, bb = {};
    struct gb_pacing_request qa = {}, qb = {}, qh = {};
    CHECK(!gb_pacing_init(&r, 85) && !gb_pacing_init(&foreign_registry, 86) &&
          !gb_pacing_gate_init(&gate, &r) && !gb_pacing_gate_init(&other_gate, &r) &&
          !gb_pacing_gate_init(&foreign_gate, &foreign_registry) &&
          !gb_pacing_source_init(&a, &r) && !gb_pacing_source_init(&b, &r) &&
          !gb_pacing_source_init(&hidden, &r) && !gb_pacing_output_init(&output, &r) &&
          !gb_pacing_bind(&ba, &a, &output) && !gb_pacing_bind(&bb, &b, &output));
    CHECK(gb_pacing_begin_gated(&a, &qa, &foreign_gate) == -EXDEV && !qa.source);
    struct gb_pacing_capture va = pac_capture(&ba), vb = pac_capture(&bb);
    CHECK(!gb_pacing_acknowledge(&ba, va) && !gb_pacing_acknowledge(&bb, vb) &&
          !gb_pacing_output_update(&output, 1, true) && !gb_pacing_begin_gated(&a, &qa, &gate) &&
          !gb_pacing_begin_gated(&b, &qb, &other_gate) &&
          !gb_pacing_begin_gated(&hidden, &qh, &gate));
    pac_settle(&r);
    CHECK(!gb_pacing_offers(&r) && gate.ready.first == &a && other_gate.ready.first == &b &&
          gate.requests == 2 && gb_pacing_gate_finish(&gate) == -EBUSY);
    struct gb_pacing_grant grant = {.sequence = 999};
    uint64_t order = r.order;
    CHECK(!gb_pacing_take(&qa, 1, va.model, &grant) && grant.sequence == 999);
    CHECK(!gb_pacing_gate_enable(&gate, true) && !gb_pacing_gate_enable(&other_gate, true) &&
          r.order == order);
    struct gb_pacing_request *first, *second;
    CHECK(gb_pacing_inspect(&r, 1, &first, &grant) == 1 &&
          gb_pacing_inspect(&r, 1, &second, &grant) == 1 && first != second);
    CHECK(!gb_pacing_gate_enable(&gate, false) && gb_pacing_offers(&r));
    CHECK(pac_take(&r, &qb).model.source == b.identity && !gb_pacing_offers(&r));
    CHECK(!gb_pacing_gate_enable(&gate, true));
    CHECK(pac_take(&r, &qa).model.source == a.identity && gate.requests == 1);
    CHECK(!gb_pacing_gate_enable(&gate, false));
    CHECK(!gb_pacing_source_close(&hidden) && gb_pacing_offers(&r));
    CHECK(pac_take(&r, &qh).status == -ESHUTDOWN && !gate.requests);
    CHECK(!gb_pacing_output_update(&output, 2, true) && !gb_pacing_begin_gated(&a, &qa, &gate));
    pac_settle(&r);
    CHECK(gate.ready.first == &a && !gb_pacing_offers(&r));
    CHECK(!gb_pacing_source_close(&a) && !gate.ready.first && gb_pacing_offers(&r));
    CHECK(pac_take(&r, &qa).status == -ESHUTDOWN && !gate.requests);
    CHECK(!gb_pacing_unbind(&ba) && !gb_pacing_unbind(&bb) && !gb_pacing_source_finish(&a) &&
          !gb_pacing_source_close(&b) && !gb_pacing_source_finish(&b) &&
          !gb_pacing_source_finish(&hidden) && !gb_pacing_output_close(&output) &&
          !gb_pacing_output_finish(&output));
    CHECK(gb_pacing_finish(&r) == -EBUSY && !gb_pacing_gate_finish(&gate) &&
          !gb_pacing_gate_finish(&other_gate) && !gb_pacing_finish(&r) &&
          !gb_pacing_gate_finish(&foreign_gate) && !gb_pacing_finish(&foreign_registry));
}

static void run_pacing(void)
{
    pac_basic();
    pac_detach_during_walk();
    pac_detached_probe_candidate();
    pac_histories();
    pac_exhaustion();
    pac_staged_publications();
    pac_staged_lifetime();
    pac_inspected_claims();
    pac_delivery_gates();
    printf("pacing record bytes: registry=%zu source=%zu output=%zu binding=%zu request=%zu "
           "capture=%zu publication=%zu change=%zu\n",
           sizeof(struct gb_pacing), sizeof(struct gb_pacing_source),
           sizeof(struct gb_pacing_output), sizeof(struct gb_pacing_binding),
           sizeof(struct gb_pacing_request), sizeof(struct gb_pacing_capture),
           sizeof(struct gb_pacing_publication), sizeof(struct gb_pacing_change));
    puts("pacing: exact source/version authority, globally ordered hint consumption, delayed "
         "fanout, blocked outputs, probe coalescing, cancellation/close, freed stale links, "
         "10000 independent-oracle histories and counter exhaustion passed");
}

/* ========================================================================== *
 * 16. model_pacing_test                                                      *
 * ========================================================================== */

static const struct gb_provider_publication_ops *const mp_ops = &gb_model_pacing_publications;
static struct gb_model *const mp_model = (void *)(uintptr_t)1;
static uint64_t mp_sequence;

static void mp_begin_group(struct gb_model_pacing *p, uint32_t count)
{
    void *transaction = nullptr;
    CHECK(!mp_ops->begin(p, 99, ++mp_sequence, count, &transaction) && transaction == p);
}

static int mp_stage(struct gb_model_pacing *p, uint32_t index, uint32_t identity, bool existing)
{
    return mp_ops->stage(p, index, identity, GB_BYTES_LITERAL("table"),
                         existing ? mp_model : nullptr, mp_model);
}

static void mp_retire_group(struct gb_model_pacing *p, uint32_t count, bool committed)
{
    for (uint32_t i = 0; i < count; ++i)
        mp_ops->retire(p, i, committed);
    mp_ops->finish(p, committed);
    CHECK(!p->active && mp_live_bytes == gb_model_pacing_allocation(p));
}

static void mp_close_sources(struct gb_model_pacing *p)
{
    CHECK(!gb_model_pacing_stop(p));
    for (unsigned i = 0;; ++i) {
        CHECK(i < 1000);
        uint32_t before = p->closing;
        int r = gb_model_pacing_progress(p, 1);
        CHECK(r >= 0 && p->closing - before <= 1);
        if (!r)
            break;
    }
    CHECK(gb_model_pacing_stopped(p));
}

static void mp_histories(void)
{
    struct gb_pacing r = {};
    struct gb_model_pacing *p = nullptr;
    struct gb_pacing_output a = {}, b = {};
    struct gb_model_subscription held = {}, other = {}, fresh = {};
    struct gb_pacing_capture old, next, unchanged;
    CHECK(!gb_pacing_init(&r, 71) && !gb_model_pacing_create(&p, &r, 99, 1 << 20));
    CHECK(!gb_pacing_output_init(&a, &r) && !gb_pacing_output_init(&b, &r));
    mp_begin_group(p, 3);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(!mp_stage(p, i, 2 - i, false));
        CHECK(gb_model_pacing_capture(p, 2 - i, &a, &held, &old) == -ENOENT && !held.owner);
    }
    CHECK(!mp_ops->commit(p));
    CHECK(!gb_model_pacing_capture(p, 0, &a, &held, &old) &&
          !gb_model_subscription_acknowledge(&held, old));
    struct gb_pacing_source *original = held.binding.source;
    mp_retire_group(p, 3, true);
    CHECK(!gb_model_pacing_capture(p, 1, &b, &other, &unchanged) &&
          !gb_model_subscription_acknowledge(&other, unchanged));
    mp_begin_group(p, 3);
    CHECK(!mp_stage(p, 0, 0, true) && !mp_stage(p, 1, 4, false) && !mp_stage(p, 2, 3, false));
    CHECK(!gb_model_pacing_capture(p, 0, &a, &held, &next) &&
          next.model.version == old.model.version);
    CHECK(!mp_ops->commit(p));
    CHECK(gb_model_subscription_acknowledge(&held, old) == -ESTALE &&
          !gb_model_subscription_acknowledge(&other, unchanged));
    CHECK(!gb_model_pacing_capture(p, 4, &a, &fresh, &next));
    CHECK(gb_model_pacing_capture(p, 3, &a, &fresh, &next) == -EXDEV);
    CHECK(!gb_model_subscription_release(&fresh));
    mp_retire_group(p, 3, true);
    CHECK(!gb_model_pacing_capture(p, 0, &a, &held, &old) && held.binding.source == original);
    mp_begin_group(p, 2);
    CHECK(!mp_stage(p, 0, 5, false) && !mp_stage(p, 1, 0, true));
    mp_retire_group(p, 2, false);
    CHECK(!gb_model_pacing_capture(p, 0, &a, &held, &next) &&
          next.model.version == old.model.version &&
          gb_model_pacing_capture(p, 5, &a, &fresh, &next) == -ENOENT);
    mp_begin_group(p, 125);
    for (uint32_t i = 0; i < 125; ++i)
        CHECK(!mp_stage(p, i, 129 - i, false));
    CHECK(!mp_ops->commit(p));
    mp_retire_group(p, 125, true);
    CHECK(p->count == 130 && held.binding.source == original &&
          !gb_model_subscription_acknowledge(&held, old));
    for (uint32_t i = 0; i < 130; ++i) {
        CHECK(!gb_model_pacing_capture(p, i, &a, &fresh, &next));
        CHECK(!gb_model_subscription_acknowledge(&fresh, next) &&
              !gb_model_subscription_release(&fresh));
    }
    mp_begin_group(p, 2);
    CHECK(!mp_stage(p, 0, 0, true) && !mp_stage(p, 1, 130, false));
    CHECK(!gb_model_pacing_stop(p));
    CHECK(gb_model_pacing_capture(p, 0, &a, &held, &next) == -ESHUTDOWN &&
          gb_model_subscription_acknowledge(&held, old) == -ESHUTDOWN &&
          mp_ops->commit(p) == -ESHUTDOWN);
    mp_close_sources(p);
    CHECK(gb_model_pacing_destroy(&p) == -EBUSY);
    CHECK(!gb_model_subscription_release(&held));
    mp_retire_group(p, 2, false);
    CHECK(gb_model_pacing_destroy(&p) == -EBUSY);
    CHECK(!gb_model_subscription_release(&other) && !gb_model_pacing_destroy(&p));
    CHECK(!gb_pacing_output_close(&a) && !gb_pacing_output_finish(&a) &&
          !gb_pacing_output_close(&b) && !gb_pacing_output_finish(&b) && !gb_pacing_finish(&r));
    CHECK(!mp_live_allocations && !mp_live_bytes);
}

static void mp_failures(void)
{
    bool completed = false;
    for (size_t fault = 1; !completed; ++fault) {
        CHECK(fault < 20);
        struct gb_pacing r = {};
        struct gb_model_pacing *p = nullptr;
        CHECK(!gb_pacing_init(&r, 72));
        mp_fail_after = fault;
        int e = gb_model_pacing_create(&p, &r, 99, 1 << 20);
        if (e) {
            CHECK(e == -ENOMEM && !p && !r.publications);
        } else {
            void *transaction = nullptr;
            e = mp_ops->begin(p, 99, ++mp_sequence, 65, &transaction);
            uint32_t staged = 0;
            if (!e) {
                for (; staged < 65; ++staged)
                    if ((e = mp_stage(p, staged, staged, false)))
                        break;
                if (!e) {
                    CHECK(!mp_ops->commit(p));
                    completed = true;
                }
                mp_retire_group(p, staged, !e);
            } else
                CHECK(!transaction);
            CHECK(!e || e == -ENOMEM);
            mp_fail_after = 0;
            if (e) {
                CHECK(!p->count && !p->live);
                mp_begin_group(p, 65);
                for (uint32_t i = 0; i < 65; ++i)
                    CHECK(!mp_stage(p, i, i, false));
                CHECK(!mp_ops->commit(p));
                mp_retire_group(p, 65, true);
            }
            mp_close_sources(p);
            CHECK(!gb_model_pacing_destroy(&p));
        }
        mp_fail_after = 0;
        CHECK(!gb_pacing_finish(&r) && !mp_live_allocations && !mp_live_bytes);
    }
    struct gb_pacing r = {};
    struct gb_model_pacing *p = nullptr;
    CHECK(!gb_pacing_init(&r, 73));
    size_t budget = sizeof(*p) + sizeof(struct gb_pacing_change);
    CHECK(!gb_model_pacing_create(&p, &r, 99, budget));
    mp_begin_group(p, 1);
    CHECK(mp_stage(p, 0, 0, false) == -ENOSPC && gb_model_pacing_allocation(p) <= budget);
    mp_retire_group(p, 0, false);
    CHECK(!gb_model_pacing_destroy(&p) && !gb_pacing_finish(&r));
    CHECK(!mp_live_allocations && !mp_live_bytes);
}

static void mp_retained_failure(void)
{
    struct gb_pacing r = {};
    struct gb_model_pacing *p = nullptr;
    struct gb_pacing_output output = {};
    struct gb_model_subscription subscription = {};
    struct gb_pacing_capture old, current;
    CHECK(!gb_pacing_init(&r, 74) && !gb_model_pacing_create(&p, &r, 99, 1 << 20));
    mp_begin_group(p, 1);
    CHECK(!mp_stage(p, 0, 0, false) && !mp_ops->commit(p));
    mp_retire_group(p, 1, true);
    CHECK(!gb_pacing_output_init(&output, &r) &&
          !gb_model_pacing_capture(p, 0, &output, &subscription, &old));
    mp_fail_after = 1;
    void *transaction = nullptr;
    CHECK(mp_ops->begin(p, 99, ++mp_sequence, 2, &transaction) == -ENOMEM && !transaction &&
          !p->active && p->count == 1 && p->live == 1);
    mp_fail_after = 0;
    CHECK(!gb_model_pacing_capture(p, 0, &output, &subscription, &current) &&
          current.model.version == old.model.version);
    r.order = UINT64_MAX - 1;
    mp_begin_group(p, 2);
    CHECK(!mp_stage(p, 0, 0, true) && !mp_stage(p, 1, 1, false) && mp_ops->commit(p) == -EOVERFLOW);
    mp_retire_group(p, 2, false);
    CHECK(!gb_model_pacing_capture(p, 0, &output, &subscription, &current) &&
          current.model.version == old.model.version);
    mp_close_sources(p);
    CHECK(!gb_model_subscription_release(&subscription) && !gb_model_pacing_destroy(&p) &&
          !gb_pacing_output_close(&output) && !gb_pacing_output_finish(&output) &&
          !gb_pacing_finish(&r));
    CHECK(!gb_pacing_init(&r, 75) && !gb_model_pacing_create(&p, &r, 99, 1 << 20));
    r.order = UINT64_MAX - 1;
    mp_begin_group(p, 1);
    CHECK(!mp_stage(p, 0, 0, false) && mp_ops->commit(p) == -EOVERFLOW && !p->count);
    mp_retire_group(p, 1, false);
    CHECK(!p->live && !r.sources);
    CHECK(!gb_model_pacing_destroy(&p) && !gb_pacing_finish(&r) && !mp_live_allocations &&
          !mp_live_bytes);
}

static void run_model_pacing(void)
{
    memset(mp_live_table, 0, sizeof(mp_live_table));
    mp_live_bytes = mp_live_allocations = mp_fail_after = 0;
    mp_sequence = 0;
    g_sv_wrap_mode = SV_WRAP_MODEL_PACING;

    mp_histories();
    mp_failures();
    mp_retained_failure();
    printf("model pacing record bytes: owner=%zu subscription=%zu source=%zu change=%zu "
           "segment-directory=%zu source-slot=%zu\n",
           sizeof(struct gb_model_pacing), sizeof(struct gb_model_subscription),
           sizeof(struct gb_pacing_source), sizeof(struct gb_pacing_change),
           sizeof(((struct gb_model_pacing *)0)->segments), sizeof(struct source_slot));
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("model pacing: atomic publication, stable table subscriptions, reversed growth, "
         "unchanged-table credit, abort/retry, bounded closure, retained bindings, exact "
         "allocation accounting and all allocation failures passed");
}

/* ========================================================================== *
 * 17. frame_plans_test                                                       *
 * ========================================================================== */

enum { FP_TABLES = 130, FP_VISIBLE = 96 };
static struct gb_reactor *fp_reactor;
static struct gb_services *fp_services;
static struct gb_pacing fp_pacing;
static struct gb_model_pacing *fp_catalog;
static struct gb_pacing_output fp_visible;
static struct gb_model_subscription fp_bindings[FP_VISIBLE];
static gb_capability fp_capability;
static struct gb_service_grant fp_description;
static uint64_t fp_issued, fp_end;
static struct capability *fp_native;

static void fp_fixture_turn(void)
{
    CHECK(test_now() < fp_end && !gb_services_progress(fp_services));
    uint64_t wake = test_now() + 1'000'000;
    CHECK(!gb_services_wait_deadline(fp_services, wake, &wake));
    struct gb_io_event events[16];
    size_t count;
    CHECK(!gb_reactor_poll(fp_reactor, events, 16, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static uint64_t fp_start_request(uint32_t count, uint64_t generation)
{
    struct gb_frame_request request = {fp_capability, fp_description.source, generation, count,
                                       GB_FRAME_REPLACE};
    uint64_t operation = ++fp_issued;
    CHECK(!gb_services_frame_begin(fp_services, 77, operation, fp_catalog, &request));
    return operation;
}

static int fp_append_target(uint64_t operation, uint32_t table, uint64_t deadline)
{
    uint8_t bytes[GB_FRAME_TARGET_BYTES];
    const struct gb_frame_target target = {table, table + 1000, UINT64_C(0x100000000) + table,
                                           deadline};
    gb_frame_target_write(bytes, &target);
    for (uint32_t at = 0; at < sizeof(bytes);) {
        uint32_t count = at % 7 + 1;
        if (count > sizeof(bytes) - at)
            count = (uint32_t)sizeof(bytes) - at;
        int r = gb_services_frame_append(fp_services, 77, fp_capability, operation,
                                         (struct gb_bytes){bytes + at, count});
        if (r)
            return r;
        at += count;
        CHECK(!gb_services_progress(fp_services));
    }
    return 0;
}

static struct gb_service_result fp_result_for(uint64_t operation)
{
    struct gb_service_result result;
    for (;;) {
        fp_fixture_turn();
        int r = gb_services_next(fp_services, &result);
        CHECK(r >= 0);
        if (r) {
            CHECK(result.kind == GB_CAP_FRAME && result.capability == fp_capability &&
                  result.operation == operation &&
                  !gb_services_validate_result(fp_services, &result));
            return result;
        }
    }
}

static struct gb_clock_observation fp_check_batch(struct gb_service_result result, uint32_t count,
                                                  int status)
{
    CHECK(!result.status && result.source_id == fp_description.source);
    struct gb_frame_result batch;
    CHECK(!gb_frame_result_read(&batch, result.bytes) && batch.count == count &&
          batch.observation.monotonic_after == result.observed_ns);
    bool seen[FP_TABLES] = {};
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_frame_result_entry entry;
        CHECK(!gb_frame_result_entry(&batch, i, &entry) && entry.table < FP_TABLES &&
              !seen[entry.table] && entry.tag == entry.table + 1000 &&
              entry.cookie == UINT64_C(0x100000000) + entry.table && entry.status == status);
        seen[entry.table] = true;
    }
    CHECK(!gb_services_ack(fp_services, 77, fp_capability, result.operation));
    return batch.observation;
}

static void fp_initialize_catalog(struct gb_model_pacing *p, uint64_t epoch, uint32_t count)
{
    void *transaction = nullptr;
    const struct gb_provider_publication_ops *ops = &gb_model_pacing_publications;
    CHECK(!ops->begin(p, epoch, 1, count, &transaction));
    for (uint32_t i = 0; i < count; ++i) {
        char name[32];
        int length = snprintf(name, sizeof(name), "table%u", i);
        CHECK(length > 0 &&
              !ops->stage(transaction, i, i, (struct gb_bytes){(uint8_t *)name, (uint32_t)length},
                          nullptr, (struct gb_model *)(uintptr_t)1));
    }
    CHECK(!ops->commit(transaction));
    for (uint32_t i = 0; i < count; ++i)
        ops->retire(transaction, i, true);
    ops->finish(transaction, true);
}

static void *fp_replace_begin(uint32_t table)
{
    void *transaction = nullptr;
    const struct gb_provider_publication_ops *ops = &gb_model_pacing_publications;
    CHECK(!ops->begin(fp_catalog, 77, 2, 1, &transaction));
    CHECK(!ops->stage(transaction, 0, table, GB_BYTES_LITERAL("updated"),
                      (struct gb_model *)(uintptr_t)1, (struct gb_model *)(uintptr_t)2));
    CHECK(!ops->commit(transaction));
    return transaction;
}

static void fp_replace_end(void *transaction)
{
    gb_model_pacing_publications.retire(transaction, 0, true);
    gb_model_pacing_publications.finish(transaction, true);
}

static void fp_acknowledge_table(uint32_t table)
{
    struct gb_pacing_capture capture;
    CHECK(table < FP_VISIBLE &&
          !gb_model_pacing_capture(fp_catalog, table, &fp_visible, &fp_bindings[table], &capture) &&
          !gb_model_subscription_acknowledge(&fp_bindings[table], capture));
}

static uint64_t fp_start_delta(uint32_t count, uint64_t generation)
{
    const struct gb_frame_request request = {fp_capability, fp_description.source, generation,
                                             count, GB_FRAME_PATCH};
    uint64_t operation = ++fp_issued;
    CHECK(!gb_services_frame_begin(fp_services, 77, operation, fp_catalog, &request));
    return operation;
}

static void fp_arm(void)
{
    do {
        fp_fixture_turn();
    } while (!fp_native->frame->receiving);
}

static void fp_error_result(uint64_t operation, int error)
{
    struct gb_service_result result = fp_result_for(operation);
    CHECK(result.status == error && !result.bytes.length &&
          !gb_services_ack(fp_services, 77, fp_capability, operation));
}

static struct frame_entry *fp_entry_for(uint32_t table)
{
    struct gb_model_frame *reference;
    CHECK(!gb_model_frame_lookup(fp_catalog, table, &fp_pacing, &reference));
    return (struct frame_entry *)reference;
}

static void fp_heap_check(void)
{
    struct frame_job *j = fp_native->frame;
    uint32_t count = 0, timed = 0, errors = 0, previous = GB_SERVICE_NONE;
    for (uint32_t i = j->first; i != GB_SERVICE_NONE; i = frame_at(j, i)->next) {
        struct frame_entry *e = frame_at(j, i);
        CHECK(count++ < FP_TABLES && e->previous == previous && e->ordinal == i && e->model.owner);
        previous = i;
        timed += frame_state(e) == FP_TIME;
        errors += frame_state(e) == FP_ERROR;
    }
    CHECK(count == j->count && previous == j->last && timed == j->heap_count);
    for (uint32_t i = 0; i < j->heap_count; ++i) {
        struct frame_entry *e = frame_at(j, j->heap[i].entry);
        CHECK(frame_state(e) == FP_TIME && e->position == i && e->deadline == j->heap[i].when &&
              (!i || j->heap[(i - 1) / 4].when <= j->heap[i].when));
    }
    count = 0;
    previous = GB_SERVICE_NONE;
    for (uint32_t i = j->error_first; i != GB_SERVICE_NONE; i = frame_at(j, i)->error.next) {
        struct frame_entry *e = frame_at(j, i);
        CHECK(count++ < FP_TABLES && frame_state(e) == FP_ERROR && e->error.previous == previous);
        previous = i;
    }
    CHECK(count == errors && previous == j->error_last);
}

static void fp_allocation_failures(struct gb_epoch_allocator *epochs,
                                   const struct gb_frame_options *options, uint64_t generation)
{
    gb_capability saved = fp_capability;
    for (unsigned fault = 1; fault <= 4; ++fault) {
        CHECK(
            !gb_services_grant_frame(fp_services, 77, &fp_pacing, epochs, options, &fp_capability));
        const struct gb_frame_request request = {fp_capability, fp_description.source, generation,
                                                 1, GB_FRAME_PATCH};
        fp_fail_allocation = fault;
        uint64_t op = ++fp_issued;
        int r = gb_services_frame_begin(fp_services, 77, op, fp_catalog, &request);
        if (fault == 1)
            CHECK(r == -ENOMEM);
        else {
            CHECK(!r && fp_append_target(op, 5, UINT64_MAX) == -ECANCELED);
            fp_error_result(op, -ENOMEM);
        }
        CHECK(!fp_fail_allocation && !fp_entry_for(5));
        CHECK(!gb_services_revoke(fp_services, 77, fp_capability));
        struct capability *p;
        while (!gb_services__lookup(fp_services, 77, fp_capability, &p))
            fp_fixture_turn();
    }
    fp_capability = saved;
}

static void fp_cancel_each_phase(struct gb_epoch_allocator *epochs,
                                 const struct gb_frame_options *options, uint64_t generation)
{
    gb_capability saved = fp_capability;
    for (enum frame_phase phase = FP_INPUT; phase <= FP_WAIT; ++phase) {
        if (phase == FP_ROLLBACK)
            continue;
        CHECK(
            !gb_services_grant_frame(fp_services, 77, &fp_pacing, epochs, options, &fp_capability));
        uint64_t op = fp_start_request(1, 0);
        CHECK(!fp_append_target(op, 5, UINT64_MAX));
        struct capability *p;
        CHECK(!gb_services__lookup(fp_services, 77, fp_capability, &p));
        while (!p->frame->receiving)
            fp_fixture_turn();
        CHECK(!gb_services_cancel(fp_services, 77, fp_capability, op));
        fp_error_result(op, -ECANCELED);
        op = fp_start_request(2, generation);
        CHECK(!fp_append_target(op, 6, UINT64_MAX));
        if (phase != FP_INPUT) {
            uint8_t bytes[GB_FRAME_TARGET_BYTES];
            const struct gb_frame_target target = {5, 1005, UINT64_C(0x100000005), frame_drop};
            gb_frame_target_write(bytes, &target);
            CHECK(!gb_services_frame_append(fp_services, 77, fp_capability, op,
                                            (struct gb_bytes){bytes, sizeof(bytes)}));
            while (p->frame->phase != phase)
                fp_fixture_turn();
        }
        CHECK(!gb_services_cancel(fp_services, 77, fp_capability, op));
        fp_error_result(op, -ECANCELED);
        CHECK(p->frame->count == 1 && (fp_entry_for(5) != nullptr) == (phase == FP_INPUT) &&
              (fp_entry_for(6) != nullptr) == (phase != FP_INPUT));
        CHECK(!gb_services_revoke(fp_services, 77, fp_capability));
        while (!gb_services__lookup(fp_services, 77, fp_capability, &p))
            fp_fixture_turn();
        CHECK(!fp_entry_for(5) && !fp_entry_for(6));
    }
    fp_capability = saved;
}

static void fp_inherited_revocation(struct gb_epoch_allocator *epochs,
                                    const struct gb_frame_options *options)
{
    struct gb_model_pacing *foreign;
    gb_capability handle;
    CHECK(!gb_model_pacing_create(&foreign, &fp_pacing, 78, 1 << 20));
    fp_initialize_catalog(foreign, 78, 1);
    CHECK(!gb_services_grant_frame(fp_services, 78, &fp_pacing, epochs, options, &handle));
    struct gb_frame_request request = {handle, fp_description.source, 0, 2, GB_FRAME_PATCH};
    CHECK(!gb_services_frame_begin(fp_services, 78, 1, foreign, &request));
    uint8_t bytes[GB_FRAME_TARGET_BYTES];
    const struct gb_frame_target value = {0, 0, 0, 0};
    gb_frame_target_write(bytes, &value);
    CHECK(!gb_services_frame_append(fp_services, 78, handle, 1,
                                    (struct gb_bytes){bytes, sizeof(bytes)}));
    struct capability *p;
    CHECK(!gb_services__lookup(fp_services, 78, handle, &p));
    gb_services__revoke_domain(fp_services, p->domain);
    CHECK(!gb_services__frame_work(p->frame));
    struct gb_service_result result;
    do {
        fp_fixture_turn();
    } while (!gb_services_next(fp_services, &result));
    CHECK(result.owner == 78 && result.status == -ECANCELED && !result.bytes.length &&
          !gb_services_ack(fp_services, 78, handle, 1));
    while (!gb_services__lookup(fp_services, 78, handle, &p))
        fp_fixture_turn();
    CHECK(!gb_model_pacing_stop(foreign));
    while (gb_model_pacing_progress(foreign, 1) > 0) {
    }
    CHECK(!gb_model_pacing_destroy(&foreign));
}

static void run_frame_plans(void)
{
    fp_fail_allocation = fp_allocation_calls = fp_interrupted_samples = 0;
    fp_issued = 0;
    memset(&fp_pacing, 0, sizeof(fp_pacing));
    memset(&fp_visible, 0, sizeof(fp_visible));
    memset(fp_bindings, 0, sizeof(fp_bindings));
    g_sv_wrap_mode = SV_WRAP_FRAME_PLANS;
    gb_services_set_turn_steps_for_test(1);

    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&fp_reactor, &config, &diagnostic) &&
          !gb_services_create(&fp_services, fp_reactor) && !gb_pacing_init(&fp_pacing, 51) &&
          !gb_model_pacing_create(&fp_catalog, &fp_pacing, 77, 1 << 20));
    fp_initialize_catalog(fp_catalog, 77, FP_TABLES);
    CHECK(!gb_pacing_output_init(&fp_visible, &fp_pacing));
    for (uint32_t i = 0; i < FP_VISIBLE; ++i)
        fp_acknowledge_table(i);
    CHECK(!gb_pacing_output_update(&fp_visible, 1, true));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 10000);
    const struct gb_frame_options options = {256 << 10, 8192};
    CHECK(
        !gb_services_grant_frame(fp_services, 77, &fp_pacing, &epochs, &options, &fp_capability) &&
        !gb_services_describe(fp_services, 77, fp_capability, &fp_description) &&
        !gb_services__lookup(fp_services, 77, fp_capability, &fp_native));
    fp_end = test_now() + 60'000'000'000;
    uint64_t gates = fp_pacing.gates;
    fp_pacing.gates = UINT64_MAX;
    gb_capability exhausted = 123;
    CHECK(gb_services_grant_frame(fp_services, 77, &fp_pacing, &epochs, &options, &exhausted) ==
              -EOVERFLOW &&
          !exhausted && fp_pacing.gates == UINT64_MAX);
    fp_pacing.gates = gates;
    uint64_t operation = fp_start_request(FP_TABLES, 0);
    for (uint32_t i = 0; i < FP_TABLES; ++i)
        CHECK(!fp_append_target(operation, i, 0));
    fp_interrupted_samples = 1;
    struct gb_clock_observation observation =
        fp_check_batch(fp_result_for(operation), FP_VISIBLE, 0);
    CHECK(!fp_interrupted_samples && fp_native->frame->count == FP_TABLES &&
          fp_native->frame->gate.requests == FP_TABLES - FP_VISIBLE);
    fp_heap_check();
    struct frame_entry *unobserved = fp_entry_for(FP_TABLES - 1);
    unsigned allocations = fp_allocation_calls;
    CHECK(!gb_pacing_output_update(&fp_visible, 2, true));
    operation = fp_start_delta(FP_VISIBLE, 0);
    for (uint32_t i = 0; i < FP_VISIBLE; ++i)
        CHECK(!fp_append_target(operation, i, 0));
    (void)fp_check_batch(fp_result_for(operation), FP_VISIBLE, 0);
    CHECK(fp_allocation_calls == allocations && fp_entry_for(FP_TABLES - 1) == unobserved);

    uint64_t before = unobserved->pacing.source->consumed;
    operation = fp_start_request(FP_TABLES, 0);
    for (uint32_t i = 0; i < FP_TABLES; ++i)
        CHECK(!fp_append_target(operation, i, 0));
    fp_arm();
    CHECK(fp_entry_for(FP_TABLES - 1) == unobserved &&
          unobserved->pacing.source->consumed == before);
    CHECK(!gb_services_cancel(fp_services, 77, fp_capability, operation));
    fp_error_result(operation, -ECANCELED);

    operation = fp_start_delta(2, 0);
    CHECK(!fp_append_target(operation, 0, UINT64_MAX) &&
          fp_append_target(operation, 0, 1) == -ECANCELED);
    fp_error_result(operation, -EEXIST);
    CHECK(fp_entry_for(0)->deadline == 0 && fp_entry_for(0)->cookie == UINT64_C(0x100000000));
    operation = fp_start_delta(2, 0);
    CHECK(!fp_append_target(operation, 0, frame_drop) &&
          fp_append_target(operation, FP_TABLES, 0) == -ECANCELED);
    fp_error_result(operation, -ENOENT);
    CHECK(fp_entry_for(0) && fp_native->frame->count == FP_TABLES);

    operation = fp_start_request(FP_TABLES, observation.generation);
    uint64_t future = observation.realtime + 3600'000'000'000;
    for (uint32_t i = 0; i < FP_TABLES; ++i)
        CHECK(!fp_append_target(operation, i, future + ((i * 97U) % FP_TABLES) * 1000U));
    fp_arm();
    fp_heap_check();
    CHECK(fp_native->frame->heap_count == FP_TABLES);
    CHECK(!gb_services_cancel(fp_services, 77, fp_capability, operation));
    fp_error_result(operation, -ECANCELED);
    bool present[FP_TABLES];
    uint64_t expected[FP_TABLES];
    for (uint32_t i = 0; i < FP_TABLES; ++i) {
        present[i] = true;
        expected[i] = future + ((i * 97U) % FP_TABLES) * 1000U;
    }
    for (uint32_t round = 0; round < 180; ++round) {
        uint32_t table = (round * 73U) % FP_TABLES;
        operation = fp_start_delta(1, observation.generation);
        uint64_t deadline = round % 3 == 0 ? frame_drop : future + (180 - round) * 9999U;
        CHECK(!fp_append_target(operation, table, deadline));
        fp_arm();
        fp_heap_check();
        present[table] = deadline != frame_drop;
        expected[table] = deadline;
        uint32_t retained = 0;
        for (uint32_t i = 0; i < FP_TABLES; ++i) {
            struct frame_entry *e = fp_entry_for(i);
            CHECK((e != nullptr) == present[i] && (!e || e->deadline == expected[i]));
            retained += present[i];
        }
        CHECK(fp_native->frame->count == retained);
        CHECK(!gb_services_cancel(fp_services, 77, fp_capability, operation));
        fp_error_result(operation, -ECANCELED);
    }
    operation = fp_start_request(2, observation.generation);
    CHECK(!fp_append_target(operation, 0, UINT64_MAX) && !fp_append_target(operation, 1, 0));
    fp_arm();
    CHECK(fp_native->frame->count == 2 && !fp_entry_for(FP_TABLES - 1));
    void *transaction = fp_replace_begin(0);
    fp_replace_end(transaction);
    CHECK(!gb_pacing_output_update(&fp_visible, 3, true));
    while (gb_pacing_progress(&fp_pacing, FP_TABLES) > 0) {
    }
    struct gb_service_result result = fp_result_for(operation);
    struct gb_frame_result batch;
    CHECK(!gb_frame_result_read(&batch, result.bytes) && batch.count == 2);
    for (uint32_t i = 0; i < batch.count; ++i) {
        struct gb_frame_result_entry e;
        CHECK(!gb_frame_result_entry(&batch, i, &e) && e.status == (e.table == 0 ? -ESTALE : 0));
    }
    uint8_t frozen[GB_FRAME_RESULT_HEADER + 2 * GB_FRAME_RESULT_BYTES];
    memcpy(frozen, result.bytes.data, sizeof(frozen));
    transaction = fp_replace_begin(1);
    fp_replace_end(transaction);
    CHECK(!memcmp(frozen, result.bytes.data, sizeof(frozen)) &&
          !gb_services_ack(fp_services, 77, fp_capability, operation));
    fp_acknowledge_table(0);
    fp_acknowledge_table(1);

    struct gb_frame_request request = {fp_capability, fp_description.source, observation.generation,
                                       FP_TABLES + 1, GB_FRAME_PATCH};
    fp_fail_allocation = 1;
    CHECK(gb_services_frame_begin(fp_services, 77, ++fp_issued, fp_catalog, &request) == -ENOMEM);
    fp_fail_allocation = 0;
    CHECK(fp_native->frame->count == 2);

    fp_allocation_failures(&epochs, &options, observation.generation);
    fp_cancel_each_phase(&epochs, &options, observation.generation);
    fp_inherited_revocation(&epochs, &options);

    gb_capability other;
    CHECK(!gb_services_grant_frame(fp_services, 77, &fp_pacing, &epochs, &options, &other));
    gb_capability saved = fp_capability;
    fp_capability = other;
    operation = fp_start_delta(1, observation.generation);
    CHECK(fp_append_target(operation, 0, frame_drop) == -ECANCELED);
    fp_error_result(operation, -EBUSY);
    CHECK(!gb_services_revoke(fp_services, 77, other));
    struct capability *other_native;
    while (!gb_services__lookup(fp_services, 77, other, &other_native))
        fp_fixture_turn();
    fp_capability = saved;
    CHECK(fp_entry_for(0));

    CHECK(!gb_pacing_output_update(&fp_visible, 4, true));
    operation = fp_start_request(2, observation.generation);
    CHECK(!fp_append_target(operation, 0, observation.realtime - 1) &&
          !fp_append_target(operation, 1, UINT64_MAX));
    (void)fp_check_batch(fp_result_for(operation), 1, 0);
    CHECK(frame_state(fp_entry_for(0)) == FP_SELECTED && frame_state(fp_entry_for(1)) == FP_TIME);
    CHECK(!gb_pacing_output_update(&fp_visible, 5, true));
    operation = fp_start_delta(0, 0);
    result = fp_result_for(operation);
    CHECK(!gb_frame_result_read(&batch, result.bytes) && batch.count == 1);
    struct gb_frame_result_entry selected;
    CHECK(!gb_frame_result_entry(&batch, 0, &selected) && selected.table == 1 && !selected.status &&
          !gb_services_ack(fp_services, 77, fp_capability, operation));

    operation = fp_start_request(1, observation.generation);
    CHECK(!fp_append_target(operation, 0, UINT64_MAX));
    fp_arm();
    CHECK(!gb_model_pacing_stop(fp_catalog));
    while (gb_model_pacing_progress(fp_catalog, 1) > 0) {
    }
    result = fp_result_for(operation);
    CHECK(!gb_frame_result_read(&batch, result.bytes) && batch.count == 1);
    struct gb_frame_result_entry closed;
    CHECK(!gb_frame_result_entry(&batch, 0, &closed) && closed.status == -ESHUTDOWN);
    memcpy(frozen, result.bytes.data, result.bytes.length);
    CHECK(!gb_services_revoke(fp_services, 77, fp_capability));
    for (unsigned i = 0; i < 10; ++i)
        fp_fixture_turn();
    CHECK(!memcmp(frozen, result.bytes.data, result.bytes.length) &&
          !gb_services_ack(fp_services, 77, fp_capability, operation));
    for (uint32_t i = 0; i < FP_VISIBLE; ++i)
        CHECK(!gb_model_subscription_release(&fp_bindings[i]));
    for (;;) {
        fp_fixture_turn();
        struct gb_service_stats stats;
        CHECK(!gb_services_stats(fp_services, &stats));
        if (!stats.capabilities && !stats.clock_pending)
            break;
    }
    CHECK(!gb_model_pacing_destroy(&fp_catalog) && !gb_services_destroy(&fp_services) &&
          !gb_pacing_output_close(&fp_visible) && !gb_pacing_output_finish(&fp_visible) &&
          !gb_pacing_finish(&fp_pacing) && !gb_reactor_destroy(&fp_reactor));
    gb_services_set_turn_steps_for_test(0);
    g_sv_wrap_mode = SV_WRAP_NONE;
    printf("persistent frames: job=%zu entry=%zu change=%zu heap-node=%zu\n",
           sizeof(struct frame_job), sizeof(struct frame_entry), sizeof(struct frame_change),
           sizeof(struct frame_deadline));
    puts("persistent plans: full/delta updates, reuse, rollback, heap edits, invalidation, "
         "frozen results, cancellation and teardown passed");
}

/* ========================================================================== *
 * 18. dial_test                                                              *
 * ========================================================================== */

static struct gb_reactor *dl_reactor;
static struct gb_epoch_allocator dl_epochs;
static uint64_t dl_generation;
static constexpr size_t dl_budget = 2 << 20;
static const char *dl_resolver;
static unsigned dl_observations;

static void dl_observed(void *context)
{
    struct gb_dial_status status;
    CHECK(gb_dial_status(context, &status) == -EBUSY);
    ++dl_observations;
}

static void dl_pump(uint64_t wake)
{
    struct gb_io_event events[64];
    size_t count;
    uint64_t end = test_deadline();
    if (wake < end)
        end = wake;
    CHECK(!gb_reactor_poll(dl_reactor, events, 64, end, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_dial_options dl_options(void)
{
    return (struct gb_dial_options){.stream = {.owner = 1,
                                               .generation = dl_generation++,
                                               .connect_operation = 1,
                                               .deadline_ns = test_deadline(),
                                               .receive_bytes = 1 << 20,
                                               .send_bytes = 4096},
                                    .resolver = dl_resolver,
                                    .epochs = &dl_epochs,
                                    .lookup = {1 << 20, 4096, 4096},
                                    .attempt_delay_ns = 30'000'000};
}

static void dl_finish_dial(struct gb_dial **d)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_dial_status s;
        CHECK(test_now() < end && !gb_dial_progress(*d, dl_budget) && !gb_dial_status(*d, &s));
        CHECK(s.allocation <= s.reserved && s.reserved <= dl_budget);
        if (s.closed)
            break;
        dl_pump(s.wake_at);
    }
    CHECK(!gb_dial_destroy(d));
}

static struct gb_dial_result dl_result(struct gb_dial *d)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_dial_status s;
        CHECK(test_now() < end && !gb_dial_progress(d, dl_budget) && !gb_dial_status(d, &s));
        CHECK(s.allocation <= s.reserved && s.reserved <= dl_budget);
        if (s.ready) {
            struct gb_dial_result out;
            CHECK(gb_dial_next(d, &out) == 1 && gb_dial_next(d, &out) == 0);
            return out;
        }
        dl_pump(s.wake_at);
    }
}

static void dl_close_stream(struct gb_stream **stream)
{
    CHECK(!gb_stream_ack(*stream, GB_STREAM_CONNECT, 1) && !gb_stream_stop(*stream, -ECANCELED));
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_stream_status s;
        CHECK(test_now() < end && !gb_stream_progress(*stream) && !gb_stream_status(*stream, &s));
        if (s.closed)
            break;
        dl_pump(s.runnable ? 0 : s.retry_at ? s.retry_at : end);
    }
    CHECK(!gb_stream_destroy(stream));
}

static void dl_exchange(struct gb_stream *stream, int peer)
{
    CHECK(send(peer, "hello", 5, MSG_NOSIGNAL) == 5 && !gb_stream_read(stream, 2));
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_stream_progress(stream));
        struct gb_stream_result r;
        int got = gb_stream_next(stream, &r);
        CHECK(got >= 0);
        if (got) {
            CHECK(r.direction == GB_STREAM_READ && r.operation == 2 && !r.status &&
                  r.bytes.length == 5 && !memcmp(r.bytes.data, "hello", 5));
            CHECK(!gb_stream_ack(stream, GB_STREAM_READ, 2));
            break;
        }
        dl_pump(end);
    }
}

static int dl_listener6(uint16_t *port)
{
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), yes = 1;
    CHECK(fd >= 0 && !setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)));
    struct sockaddr_in6 address = {
        .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT, .sin6_port = htons(*port)};
    CHECK(!bind(fd, (void *)&address, sizeof(address)) && !listen(fd, 8));
    socklen_t length = sizeof(address);
    CHECK(!getsockname(fd, (void *)&address, &length));
    *port = ntohs(address.sin6_port);
    return fd;
}

static void dl_tcp_cases(void)
{
    uint16_t port = 0;
    int server = dl_listener6(&port);
    for (unsigned i = 0; i < 4; ++i) {
        char marker_path[] = "/tmp/gaybar-dial-marker-XXXXXX", lookup[96];
        int marker = -1;
        struct gb_dial_target target = {.kind = GB_DIAL_HOST,
                                        .host = {.name = i == 0   ? GB_BYTES_LITERAL("fallback")
                                                         : i == 1 ? GB_BYTES_LITERAL("many")
                                                                  : GB_BYTES_LITERAL("hang"),
                                                 .port = port}};
        if (i == 2) {
            marker = mkstemp(marker_path);
            int n = snprintf(lookup, sizeof(lookup), "hang:%s", marker_path);
            CHECK(marker >= 0 && n > 0 && (size_t)n < sizeof(lookup));
            target.host.name = (struct gb_bytes){(uint8_t *)lookup, (uint32_t)n};
        }
        struct gb_dial_options o = dl_options();
        if (i == 3)
            o.stream.deadline_ns = test_now() + 100'000'000;
        struct gb_dial *d;
        CHECK(gb_dial_start(&d, dl_reactor, &target, &o, 1) == -ENOSPC && !d);
        CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
        CHECK(!gb_dial_observe(d, dl_observed, d));
        if (i == 2) {
            uint64_t end = test_deadline();
            char byte;
            while (pread(marker, &byte, 1, 0) == 0) {
                CHECK(test_now() < end && !gb_dial_progress(d, dl_budget));
                struct gb_dial_status status;
                CHECK(!gb_dial_status(d, &status) && !status.ready);
                uint64_t wake = test_now() + 1'000'000;
                dl_pump(status.wake_at < wake ? status.wake_at : wake);
            }
            CHECK(byte == 'R');
            struct sockaddr_in6 address = {.sin6_family = AF_INET6,
                                           .sin6_addr = IN6ADDR_LOOPBACK_INIT,
                                           .sin6_port = htons(port)};
            struct gb_dial_target other = {
                .kind = GB_DIAL_PEER, .peer = {.path_fd = -1, .address_bytes = sizeof(address)}};
            memcpy(&other.peer.address, &address, sizeof(address));
            struct gb_dial_options second_options = dl_options();
            struct gb_dial *second;
            CHECK(!gb_dial_start(&second, dl_reactor, &other, &second_options, dl_budget));
            struct gb_dial_result independent = dl_result(second);
            CHECK(!independent.connected.status && independent.stream);
            int peer = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
            CHECK(peer >= 0);
            dl_finish_dial(&second);
            dl_exchange(independent.stream, peer);
            dl_close_stream(&independent.stream);
            gb_peer_destroy(&independent.peer);
            CHECK(!close(peer));
            CHECK(!gb_dial_stop(d, -ECANCELED));
        }
        struct gb_dial_result r = dl_result(d);
        if (i < 2) {
            CHECK(!r.connected.status && r.stream && r.peer.path_fd == -1 &&
                  r.peer.address.ss_family == AF_INET6);
            int peer = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
            CHECK(peer >= 0);
            dl_finish_dial(&d);
            dl_exchange(r.stream, peer);
            dl_close_stream(&r.stream);
            CHECK(!close(peer));
        } else {
            CHECK(r.connected.status == (i == 2 ? -ECANCELED : -ETIMEDOUT) && !r.stream);
            dl_finish_dial(&d);
        }
        gb_peer_destroy(&r.peer);
        if (marker >= 0)
            CHECK(!close(marker) && !unlink(marker_path));
    }
    CHECK(!close(server));
}

static void dl_race(void)
{
    int server4 = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(server4 >= 0 && !bind(server4, (void *)&a, sizeof(a)) && !listen(server4, 1));
    socklen_t length = sizeof(a);
    CHECK(!getsockname(server4, (void *)&a, &length));
    int fill[2];
    for (unsigned i = 0; i < 2; ++i) {
        fill[i] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        CHECK(fill[i] >= 0);
        int r = connect(fill[i], (void *)&a, sizeof(a));
        CHECK(!r || errno == EINPROGRESS);
        struct pollfd p = {fill[i], POLLOUT, 0};
        CHECK(poll(&p, 1, 1000) == 1);
        int error;
        socklen_t n = sizeof(error);
        CHECK(!getsockopt(fill[i], SOL_SOCKET, SO_ERROR, &error, &n) && !error);
    }
    uint16_t port = ntohs(a.sin_port);
    int server6 = dl_listener6(&port);
    struct gb_dial_target target = {.kind = GB_DIAL_HOST, .host = {GB_BYTES_LITERAL("race"), port}};
    struct gb_dial_options o = dl_options();
    struct gb_dial *d;
    CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
    struct gb_dial_result r = dl_result(d);
    CHECK(!r.connected.status && r.peer.address.ss_family == AF_INET6);
    int peer = accept4(server6, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(peer >= 0);
    dl_finish_dial(&d);
    dl_exchange(r.stream, peer);
    dl_close_stream(&r.stream);
    gb_peer_destroy(&r.peer);
    CHECK(!close(peer) && !close(server6) && !close(fill[0]) && !close(fill[1]) && !close(server4));
}

static int dl_unix_listener(int root)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int n = snprintf(address.sun_path, sizeof(address.sun_path), "/proc/self/fd/%d/server", root);
    CHECK(n > 0 && (size_t)n < sizeof(address.sun_path));
    CHECK(fd >= 0 &&
          !bind(fd, (void *)&address,
                (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1)) &&
          !listen(fd, 8));
    return fd;
}

static void dl_unix_cases(void)
{
    char directory[] = "/tmp/gaybar-dial-XXXXXX";
    CHECK(mkdtemp(directory));
    int base = open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC);
    char child[161];
    memset(child, 'a', sizeof(child) - 1);
    child[sizeof(child) - 1] = 0;
    CHECK(base >= 0 && !mkdirat(base, child, 0700));
    int root = openat(base, child, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int original = dl_unix_listener(root);
    char name[180];
    CHECK(snprintf(name, sizeof(name), "%s/server", child) > 0);
    struct gb_dial_target target = {.kind = GB_DIAL_PATH, .path = {name, base, 0}};
    struct gb_dial_options o = dl_options();
    struct gb_dial *d;
    CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
    CHECK(!close(base));
    struct gb_dial_result first = dl_result(d);
    CHECK(!first.connected.status && first.peer.path_fd >= 0);
    int accepted = accept4(original, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(accepted >= 0);
    dl_finish_dial(&d);
    dl_exchange(first.stream, accepted);
    dl_close_stream(&first.stream);
    CHECK(!close(accepted) && !unlinkat(root, "server", 0));
    int replacement = dl_unix_listener(root);
    target = (struct gb_dial_target){.kind = GB_DIAL_PEER, .peer = first.peer};
    o = dl_options();
    CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
    gb_peer_destroy(&first.peer);
    struct gb_dial_result pinned = dl_result(d);
    CHECK(!pinned.connected.status && pinned.peer.path_fd >= 0);
    accepted = accept4(original, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(accepted >= 0 && accept4(replacement, nullptr, nullptr, SOCK_CLOEXEC) < 0 &&
          errno == EAGAIN);
    dl_finish_dial(&d);
    dl_close_stream(&pinned.stream);
    gb_peer_destroy(&pinned.peer);
    CHECK(!close(accepted));
    target = (struct gb_dial_target){.kind = GB_DIAL_PATH, .path = {"server", root, 0}};
    o = dl_options();
    CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
    struct gb_dial_result fresh = dl_result(d);
    CHECK(!fresh.connected.status);
    accepted = accept4(replacement, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(accepted >= 0);
    dl_finish_dial(&d);
    dl_close_stream(&fresh.stream);
    gb_peer_destroy(&fresh.peer);
    CHECK(!close(accepted) && !close(original) && !close(replacement) &&
          !unlinkat(root, "server", 0));
    target.path.name = "absent";
    o = dl_options();
    CHECK(!gb_dial_start(&d, dl_reactor, &target, &o, dl_budget));
    struct gb_dial_result absent = dl_result(d);
    CHECK(absent.connected.status == -ENOENT && !absent.stream);
    dl_finish_dial(&d);
    CHECK(!close(root));
    base = open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(base >= 0 && !unlinkat(base, child, AT_REMOVEDIR) && !close(base) && !rmdir(directory));
}

static void run_dial(void)
{
    char dial_peer[PATH_MAX];
    gb_test_build_path(dial_peer, sizeof(dial_peer), "tests/dial-peer");
    dl_resolver = dial_peer;
    dl_generation = 1;
    dl_observations = 0;

    unsigned before = sv_descriptors();
    gb_epoch_init(&dl_epochs, 100);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&dl_reactor, &config, &diagnostic));
    dl_tcp_cases();
    dl_race();
    dl_unix_cases();
    CHECK(dl_observations && !gb_reactor_destroy(&dl_reactor) && sv_descriptors() == before);
    puts("dial: resolver ownership, IPv4/IPv6 selection, blocked-first racing, full winner buffer, "
         "lookup cancel/timeout, long relative Unix paths, pinned inode across replacement, "
         "new-path generation and complete descriptor retirement passed");
}

/* ========================================================================== *
 * 19. dial_fault_test                                                        *
 * ========================================================================== */

static struct gb_reactor *df_reactor;

static void df_pump(uint64_t when)
{
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(df_reactor, events, 32, when, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_dial_result df_finish(struct gb_dial **dial, size_t budget)
{
    struct gb_dial_result result = {.peer = {.path_fd = -1}};
    uint64_t end = test_deadline();
    bool taken = false;
    for (;;) {
        CHECK(test_now() < end && !gb_dial_progress(*dial, budget));
        if (!taken) {
            int got = gb_dial_next(*dial, &result);
            CHECK(got >= 0);
            taken = got;
        }
        struct gb_dial_status status;
        CHECK(!gb_dial_status(*dial, &status) && status.allocation <= status.reserved &&
              status.reserved <= budget);
        if (status.closed)
            break;
        df_pump(status.wake_at < end ? status.wake_at : end);
    }
    CHECK(taken && !gb_dial_destroy(dial));
    return result;
}

static void df_close_stream(struct gb_stream **s)
{
    CHECK(!gb_stream_ack(*s, GB_STREAM_CONNECT, 1) && !gb_stream_stop(*s, -ECANCELED));
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_stream_progress(*s));
        struct gb_stream_status status;
        CHECK(!gb_stream_status(*s, &status));
        if (status.closed)
            break;
        df_pump(status.runnable ? 0 : status.retry_at ? status.retry_at : end);
    }
    CHECK(!gb_stream_destroy(s));
}

static void df_scheduling(void)
{
    df_synthetic_schedule = true;
    struct gb_dial d = {.owner = gb_dial__owner_cookie()};
    enum { COUNT = 137 };
    struct gb_dial_attempt *items = __real_calloc(COUNT, sizeof(*items));
    CHECK(items);
    for (unsigned i = 0; i < COUNT; ++i)
        items[i] = (struct gb_dial_attempt){.dial = &d, .stream = (void *)&items[i], .order = i};
    uint64_t random = 817;
    df_schedule_notification = gb_dial__attempt_changed;
    for (unsigned turn = 0; turn < 20000; ++turn) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        struct gb_dial_attempt *a = &items[random % COUNT];
        unsigned choice = (unsigned)(random >> 8) % 3;
        df_fake_status = (struct gb_stream_status){
            .runnable = choice == 0, .retry_at = choice == 1 ? (random >> 16) % 10000 + 1 : 0};
        df_enqueue_during_progress = (random >> 32) & 1;
        df_schedule_context = a;
        CHECK(!gb_dial__attempt_step(a, 0));
        struct gb_dial_attempt *minimum = nullptr;
        unsigned ready = 0, retries = 0;
        for (unsigned i = 0; i < COUNT; ++i) {
            ready += items[i].place == GB_DIAL_PLACE_READY;
            if (items[i].place == GB_DIAL_PLACE_RETRY) {
                ++retries;
                if (!minimum || items[i].retry_at < minimum->retry_at ||
                    (items[i].retry_at == minimum->retry_at && items[i].order < minimum->order))
                    minimum = &items[i];
            }
        }
        CHECK(d.retry_first == minimum);
        struct gb_dial_attempt *previous = nullptr, *p = d.ready_head;
        for (unsigned i = 0; i < ready; ++i) {
            CHECK(p && p->place == GB_DIAL_PLACE_READY && p->link.ready.previous == previous);
            previous = p;
            p = p->link.ready.next;
        }
        CHECK(!p && d.ready_tail == previous);
        unsigned actual_retries = 0;
        RB_FOREACH(p, gb_dial_attempt_retries, &d.retries)
        {
            CHECK(p->place == GB_DIAL_PLACE_RETRY);
            ++actual_retries;
        }
        CHECK(actual_retries == retries);
    }
    for (unsigned i = 0; i < COUNT; ++i)
        gb_dial__unqueue(&items[i]);
    CHECK(!d.ready_head && !d.ready_tail && !d.retry_first && !RB_ROOT(&d.retries));
    __real_free(items);
    df_synthetic_schedule = false;
}

static void df_cancellation_failure(void)
{
    df_synthetic_retire = true;
    struct gb_dial d = {.owner = gb_dial__owner_cookie(),
                        .options.stream.owner = 7,
                        .stage = GB_DIAL_STAGE_WAIT_OPEN,
                        .io = 11,
                        .cancel = 12,
                        .cancel_sent = true,
                        .stopping = true,
                        .path_fd = -1};
    struct gb_io_event event = {.context = &d, .owner = 8, .ticket = 12, .result = -ENOMEM};
    CHECK(gb_dial__path_event(&d, &event) == -EPROTO && d.io == 11 && d.cancel == 12);
    event.owner = 7;
    event.context = &event;
    CHECK(gb_dial__path_event(&d, &event) == -EPROTO && d.io == 11 && d.cancel == 12);
    event.context = &d;
    uint64_t before = test_now();
    CHECK(!gb_dial__path_event(&d, &event) && d.io == 11 && !d.cancel && !d.cancel_sent &&
          d.retry_at > before && !d.ready);
    struct gb_dial_status status;
    CHECK(!gb_dial_status(&d, &status) && !status.closed && status.wake_at == d.retry_at);
    d.io = 21;
    d.cancel = 22;
    CHECK(gb_dial__path_event(&d, &event) == -ESTALE && d.io == 21 && d.cancel == 22);
    df_synthetic_retire = false;
}

static void run_dial_fault(void)
{
    df_allocations = df_fail_at = df_preparations = df_fail_preparations = 0;
    df_synthetic_schedule = df_synthetic_retire = df_enqueue_during_progress = false;
    g_sv_wrap_mode = SV_WRAP_DIAL_FAULT;

    df_scheduling();
    df_cancellation_failure();
    unsigned before = sv_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&df_reactor, &config, &diagnostic));
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(listener >= 0 && !bind(listener, (void *)&address, sizeof(address)) &&
          !listen(listener, 8));
    socklen_t length = sizeof(address);
    CHECK(!getsockname(listener, (void *)&address, &length));
    struct gb_dial_target target = {.kind = GB_DIAL_PEER,
                                    .peer = {.path_fd = -1, .address_bytes = sizeof(address)}};
    memcpy(&target.peer.address, &address, sizeof(address));
    struct gb_dial_options options = {.stream = {.owner = 7,
                                                 .generation = 1,
                                                 .connect_operation = 1,
                                                 .receive_bytes = 4096,
                                                 .send_bytes = 4096,
                                                 .deadline_ns = test_deadline()}};
    size_t minimum;
    CHECK(!gb_dial_initial_reservation(target.kind, &options, &minimum));
    struct gb_dial *d;
    df_allocations = 0;
    df_fail_at = 1;
    CHECK(gb_dial_start(&d, df_reactor, &target, &options, minimum) == -ENOMEM && !d);
    df_fail_at = 0;
    CHECK(gb_dial_start(&d, df_reactor, &target, &options, minimum - 1) == -ENOSPC && !d);
    for (unsigned mode = 0; mode < 3; ++mode) {
        df_allocations = df_preparations = 0;
        df_fail_at = mode == 0 ? 2 : 0;
        df_fail_preparations = mode == 1 ? 2 : mode == 2 ? UINT_MAX : 0;
        options.stream.generation++;
        options.stream.deadline_ns = mode == 2 ? test_now() + 30'000'000 : test_deadline();
        CHECK(!gb_dial_start(&d, df_reactor, &target, &options, minimum));
        struct gb_dial_result r = df_finish(&d, minimum);
        int peer = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        CHECK(peer >= 0 && accept4(listener, nullptr, nullptr, SOCK_CLOEXEC) < 0 &&
              errno == EAGAIN);
        if (mode < 2) {
            CHECK(!r.connected.status && r.stream &&
                  (mode ? df_preparations == 3 : df_allocations == 3));
            df_close_stream(&r.stream);
        } else
            CHECK(r.connected.status == -ETIMEDOUT && !r.stream);
        gb_peer_destroy(&r.peer);
        CHECK(!close(peer));
    }
    df_fail_preparations = 0;
    struct gb_epoch_allocator exhausted;
    gb_epoch_init(&exhausted, 0);
    target = (struct gb_dial_target){.kind = GB_DIAL_HOST,
                                     .host = {GB_BYTES_LITERAL("localhost"), 6600}};
    options.epochs = &exhausted;
    options.resolver = "/never-invoked";
    options.lookup = (struct gb_preparer_limits){4096, 32, 128};
    options.attempt_delay_ns = 250'000'000;
    options.stream.deadline_ns = test_deadline();
    CHECK(!gb_dial_initial_reservation(target.kind, &options, &minimum) &&
          !gb_dial_start(&d, df_reactor, &target, &options, minimum));
    struct gb_dial_result r = df_finish(&d, minimum);
    CHECK(r.connected.status == -EOVERFLOW && !r.stream);
    CHECK(!close(listener) && !gb_reactor_destroy(&df_reactor) && sv_descriptors() == before);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("dial faults: observer/retry queue transitions, allocation retry, winner receive "
         "admission, timeout during preparation, exact minimum quota, failed cancellation CQEs, "
         "stale context/ticket denial, epoch exhaustion and descriptor retirement passed");
}

/* ========================================================================== *
 * 20. resolver_service_test                                                  *
 * ========================================================================== */

enum rs_wanted { RS_READY, RS_RESULT, RS_CLOSED };

static void rs_await(struct gb_reactor *r, struct gb_resolver *s, enum rs_wanted wanted)
{
    uint64_t deadline = test_deadline();
    for (;;) {
        struct gb_resolver_status status;
        CHECK(test_now() < deadline && gb_resolver_progress(s) == 0 &&
              gb_resolver_status(s, &status) == 0);
        if (wanted == RS_READY    ? status.ready
            : wanted == RS_RESULT ? status.pending
                                  : status.closed)
            return;
        CHECK(!status.closed);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 32, deadline, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void rs_save_env(const char *key, char **out)
{
    const char *v = getenv(key);
    *out = v ? strdup(v) : nullptr;
    if (v)
        CHECK(*out != nullptr);
}

static void rs_restore_env(const char *key, char *saved)
{
    if (saved) {
        CHECK(setenv(key, saved, 1) == 0);
        __real_free(saved);
    } else {
        CHECK(unsetenv(key) == 0);
    }
}

static void run_resolver_service(void)
{
    char resolver_bin[PATH_MAX], resolver_peer[PATH_MAX];
    gb_test_build_path(resolver_bin, sizeof(resolver_bin), "libexec/gaybar-resolve");
    gb_test_build_path(resolver_peer, sizeof(resolver_peer), "tests/resolver-peer");

    char *saved_ld = nullptr, *saved_ro = nullptr, *saved_ha = nullptr, *saved_un = nullptr;
    rs_save_env("LOCALDOMAIN", &saved_ld);
    rs_save_env("RES_OPTIONS", &saved_ro);
    rs_save_env("HOSTALIASES", &saved_ha);
    rs_save_env("GAYBAR_RESOLVER_UNRELATED", &saved_un);

    unsigned before = sv_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    struct gb_reactor *reactor;
    CHECK(!gb_reactor_create(&reactor, &config, &diagnostic));
    struct gb_preparer_limits limits = {
        .artifact_bytes = 1 << 20, .max_input_bytes = 4096, .max_output_bytes = 4096};
    struct gb_resolver *s;
    uint64_t sequence = 99;
    CHECK(!gb_resolver_start(&s, reactor, 1, resolver_bin, &limits, test_deadline()));
    CHECK(gb_resolver_submit(s, GB_BYTES_LITERAL("127.0.0.1"), 6600, test_deadline(), &sequence) ==
              -EBUSY &&
          sequence == 99);
    rs_await(reactor, s, RS_READY);
    const struct gb_bytes names[] = {GB_BYTES_LITERAL("127.0.0.1"), GB_BYTES_LITERAL("::1"),
                                     GB_BYTES_LITERAL("bad\0name"), GB_BYTES_LITERAL("\xc0\x80"),
                                     GB_BYTES_LITERAL("127.0.0.1")};
    for (unsigned i = 0; i < 5; ++i) {
        CHECK(gb_resolver_submit(s, names[i], 6600, test_now() - 1, &sequence) == -ETIMEDOUT);
        CHECK(!gb_resolver_submit(s, names[i], 6600, test_deadline(), &sequence));
        CHECK(gb_resolver_submit(s, names[i], 6600, test_deadline(), &sequence) == -EBUSY);
        rs_await(reactor, s, RS_RESULT);
        struct gb_resolver_result result;
        CHECK(gb_resolver_next(s, &result) == 1 && result.sequence == sequence &&
              gb_resolver_next(s, &result) == 0);
        if (i == 2 || i == 3)
            CHECK(result.status == (i == 2 ? -EINVAL : -EILSEQ) && !result.count &&
                  !result.addresses.data);
        else {
            CHECK(!result.status && !result.gai_error && result.count == 1);
            struct sockaddr_storage address;
            socklen_t length;
            CHECK(!gb_ip_address_decode(result.addresses, &address, &length));
            CHECK(address.ss_family == (i == 1 ? AF_INET6 : AF_INET));
            if (i == 1) {
                struct sockaddr_in6 a;
                memcpy(&a, &address, sizeof(a));
                CHECK(IN6_IS_ADDR_LOOPBACK(&a.sin6_addr) && a.sin6_port == htons(6600));
            } else {
                struct sockaddr_in a;
                memcpy(&a, &address, sizeof(a));
                CHECK(a.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && a.sin_port == htons(6600));
            }
            if (i == 4) {
                uint8_t saved[GB_IP_ADDRESS_BYTES];
                memcpy(saved, result.addresses.data, sizeof(saved));
                CHECK(!gb_resolver_stop(s, test_deadline()));
                rs_await(reactor, s, RS_CLOSED);
                CHECK(!gb_resolver_destroy(&s) &&
                      !memcmp(saved, result.addresses.data, sizeof(saved)));
            }
        }
        if (i < 4)
            CHECK(gb_resolver_destroy(&s) == -EBUSY);
        gb_resolver_result_destroy(&result);
    }
    CHECK(!s);
    for (unsigned budget = 0; budget < 3; ++budget) {
        limits.artifact_bytes = budget == 0 ? 1 : budget == 1 ? 70 : 71;
        CHECK(
            !gb_resolver_start(&s, reactor, 100 + budget, resolver_bin, &limits, test_deadline()));
        rs_await(reactor, s, RS_READY);
        for (unsigned repeat = 0; repeat < 2; ++repeat) {
            CHECK(!gb_resolver_submit(s, GB_BYTES_LITERAL("127.0.0.1"), 6600, test_deadline(),
                                      &sequence));
            rs_await(reactor, s, RS_RESULT);
            struct gb_resolver_result result;
            CHECK(gb_resolver_next(s, &result) == 1 && result.status == (budget < 2 ? -ENOSPC : 0));
            gb_resolver_result_destroy(&result);
        }
        CHECK(!gb_resolver_stop(s, test_deadline()));
        rs_await(reactor, s, RS_CLOSED);
        CHECK(!gb_resolver_destroy(&s));
    }
    limits.artifact_bytes = 1 << 20;
    CHECK(!setenv("LOCALDOMAIN", "example.invalid", 1) && !setenv("RES_OPTIONS", "attempts:1", 1) &&
          !setenv("HOSTALIASES", "/unused/gaybar-aliases", 1) &&
          !setenv("GAYBAR_RESOLVER_UNRELATED", "not inherited", 1));
    for (unsigned i = 0; i < 5; ++i) {
        CHECK(!gb_resolver_start(&s, reactor, i + 2, resolver_peer, &limits, test_deadline()));
        rs_await(reactor, s, RS_READY);
        struct gb_bytes host = i < 2    ? GB_BYTES_LITERAL("h")
                               : i == 2 ? GB_BYTES_LITERAL("m")
                               : i == 3 ? GB_BYTES_LITERAL("e")
                                        : GB_BYTES_LITERAL("r");
        CHECK(!gb_resolver_submit(s, host, 6600, test_now() + 150'000'000, &sequence));
        if (!i)
            CHECK(!gb_resolver_stop(s, test_deadline()));
        rs_await(reactor, s, RS_CLOSED);
        struct gb_resolver_result result;
        CHECK(gb_resolver_next(s, &result) == 1 && result.sequence == sequence &&
              result.status < 0 && !result.count);
        CHECK(i == 0             ? result.status == -ECANCELED
              : i == 1           ? result.status == -ETIMEDOUT
              : i == 2 || i == 4 ? result.status == -EPROTO
                                 : true);
        gb_resolver_result_destroy(&result);
        CHECK(!gb_resolver_destroy(&s));
    }
    CHECK(!gb_reactor_destroy(&reactor) && sv_descriptors() == before);

    rs_restore_env("LOCALDOMAIN", saved_ld);
    rs_restore_env("RES_OPTIONS", saved_ro);
    rs_restore_env("HOSTALIASES", saved_ha);
    rs_restore_env("GAYBAR_RESOLVER_UNRELATED", saved_un);
    puts("resolver service: real numeric IPv4/IPv6, invalid names, result/input leases, "
         "stop, hung lookup timeout/cancel, contradictory reply, child exit and FD retirement "
         "passed");
}

/* ========================================================================== *
 * 21. resolver_service_fault_test                                            *
 * ========================================================================== */

static struct gb_resolver rsf_fresh(void)
{
    rsf_head = rsf_notice_count = rsf_aborts = rsf_stops = 0;
    memset(rsf_reply_bytes, 0, sizeof(rsf_reply_bytes));
    gb_put_u32(rsf_reply_bytes, sizeof(rsf_reply_bytes) - 4);
    gb_put_u32(rsf_reply_bytes + 12, 1);
    rsf_reply_bytes[GB_LOOKUP_HEADER] = 4;
    rsf_reply_bytes[GB_LOOKUP_HEADER + 2] = 25;
    rsf_reply_bytes[GB_LOOKUP_HEADER + 3] = 200;
    rsf_reply_bytes[GB_LOOKUP_HEADER + 12] = 127;
    rsf_reply_bytes[GB_LOOKUP_HEADER + 15] = 1;
    return (struct gb_resolver){.owner = gb_resolver__owner_cookie(),
                                .worker = (void *)rsf_notices,
                                .sequence = 9,
                                .input_limit = 4096,
                                .ready = true,
                                .busy = true};
}

static void rsf_notice(enum gb_worker_notice_kind kind, int status)
{
    CHECK(rsf_notice_count < 8);
    rsf_notices[rsf_notice_count++] = (struct gb_worker_notice){.kind = kind,
                                                                .status = status,
                                                                .sequence = 9,
                                                                .bytes = rsf_reply_bytes,
                                                                .length = sizeof(rsf_reply_bytes),
                                                                .records = 1};
}

static void run_resolver_service_fault(void)
{
    rsf_start_error = 0;
    rsf_partial_start = rsf_allocation_failure = false;
    g_sv_wrap_mode = SV_WRAP_RESOLVER_FAULT;

    struct gb_resolver invalid_stop = rsf_fresh();
    CHECK(gb_resolver_stop(&invalid_stop, 0) == -EINVAL &&
          gb_resolver_stop(&invalid_stop, UINT64_MAX) == -EINVAL && invalid_stop.busy &&
          !invalid_stop.closing && !rsf_aborts && !rsf_stops);
    for (unsigned mode = 0; mode < 11; ++mode) {
        struct gb_resolver s = rsf_fresh();
        rsf_notice(GB_WORKER_NOTICE_RESULT, 0);
        switch (mode) {
        case 0:
            ++rsf_notices[0].sequence;
            break;
        case 1:
            rsf_notices[0].length = 15;
            break;
        case 2:
            rsf_notices[0].records = 2;
            break;
        case 3:
            gb_put_u32(rsf_reply_bytes, sizeof(rsf_reply_bytes));
            break;
        case 4:
            gb_put_u32(rsf_reply_bytes + 4, 1);
            break;
        case 5:
            gb_put_u32(rsf_reply_bytes + 12, 0);
            break;
        case 6:
            rsf_notices[0].has_resource = true;
            break;
        case 7:
            gb_put_u32(rsf_reply_bytes + 4, (uint32_t)-EIO);
            break;
        case 8:
            gb_put_u32(rsf_reply_bytes + 8, 1);
            break;
        case 9:
            gb_put_u32(rsf_reply_bytes + 12, UINT32_MAX);
            break;
        case 10:
            rsf_notices[0].status = -EIO;
            break;
        }
        CHECK(!gb_resolver_progress(&s) && rsf_aborts == 1 && s.busy && !s.pending);
        struct gb_resolver_result result;
        CHECK(gb_resolver_next(&s, &result) == 0);
        rsf_notice(GB_WORKER_NOTICE_CLOSED, -EPROTO);
        CHECK(!gb_resolver_progress(&s) && gb_resolver_next(&s, &result) == 1 &&
              result.status == -EPROTO && !result.count && !result.addresses.data);
        gb_resolver_result_destroy(&result);
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        struct gb_resolver s = rsf_fresh();
        rsf_notice(GB_WORKER_NOTICE_RESULT, 0);
        CHECK(!gb_resolver_progress(&s) && !s.busy && s.pending);
        struct gb_resolver_result result;
        CHECK(gb_resolver_next(&s, &result) == 1 && !result.status);
        if (mode == 0) {
            CHECK(!gb_resolver_stop(&s, test_deadline()) && rsf_stops == 1 && s.stopped);
            CHECK(!gb_resolver_progress(&s) && rsf_stops == 1 &&
                  !memcmp(result.addresses.data, rsf_reply_bytes + GB_LOOKUP_HEADER,
                          GB_IP_ADDRESS_BYTES));
        } else {
            rsf_notice(GB_WORKER_NOTICE_FAILED, -ECHILD);
            rsf_notice(GB_WORKER_NOTICE_CLOSED, -ECHILD);
            CHECK(!gb_resolver_progress(&s) && s.closed && !s.pending &&
                  !memcmp(result.addresses.data, rsf_reply_bytes + GB_LOOKUP_HEADER,
                          GB_IP_ADDRESS_BYTES));
        }
        gb_resolver_result_destroy(&result);
    }
    struct gb_preparer_limits limits = {1 << 20, 4096, 4096};
    for (unsigned partial = 0; partial < 2; ++partial) {
        (void)rsf_fresh();
        rsf_start_error = -ENOMEM;
        rsf_partial_start = partial;
        struct gb_resolver *s;
        CHECK(gb_resolver_start(&s, (void *)rsf_notices, 5, "/trusted", &limits, test_deadline()) ==
                  -ENOMEM &&
              !!s == !!partial);
        if (s) {
            CHECK(gb_resolver_destroy(&s) == -EBUSY);
            rsf_notice(GB_WORKER_NOTICE_CLOSED, -ENOMEM);
            CHECK(!gb_resolver_progress(s) && !gb_resolver_destroy(&s));
        }
    }
    rsf_allocation_failure = true;
    struct gb_resolver *s = (void *)rsf_notices;
    CHECK(gb_resolver_start(&s, (void *)rsf_notices, 6, "/trusted", &limits, test_deadline()) ==
              -ENOMEM &&
          !s);
    rsf_allocation_failure = false;
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("resolver client: malformed replies, delayed input release, retained results after child "
         "failure, independent result ownership, allocation and partial startup passed");
}

/* ========================================================================== *
 * 22. lookup_test                                                            *
 * ========================================================================== */

static void lk_address_codec(void)
{
    struct sockaddr_in6 original = {.sin6_family = AF_INET6,
                                    .sin6_port = htons(6600),
                                    .sin6_flowinfo = htonl(0x12345),
                                    .sin6_scope_id = 9};
    CHECK(inet_pton(AF_INET6, "fe80::1234", &original.sin6_addr) == 1);
    uint8_t wire[GB_IP_ADDRESS_BYTES];
    CHECK(gb_ip_address_encode(wire, (void *)&original, sizeof(original)) == 0);
    CHECK(wire[0] == 6 && !wire[1] && wire[2] == 25 && wire[3] == 200 && wire[4] == 9 && !wire[5] &&
          !wire[6] && !wire[7] && wire[8] == 0 && wire[9] == 1 && wire[10] == 0x23 &&
          wire[11] == 0x45 && wire[12] == 0xfe && wire[13] == 0x80);
    struct sockaddr_storage decoded;
    socklen_t length;
    CHECK(gb_ip_address_decode((struct gb_bytes){wire, sizeof(wire)}, &decoded, &length) == 0 &&
          length == sizeof(original) && !memcmp(&decoded, &original, sizeof(original)));
    struct sockaddr_storage saved = decoded;
    for (unsigned i = 0; i < sizeof(wire); ++i) {
        uint8_t old = wire[i];
        wire[i] = 1;
        if (i < 2)
            CHECK(gb_ip_address_decode((struct gb_bytes){wire, sizeof(wire)}, &decoded, &length) ==
                      -EPROTO &&
                  !memcmp(&saved, &decoded, sizeof(saved)));
        wire[i] = old;
    }
}

static void run_lookup(void)
{
    lk_injected_error = lk_injected_errno = 0;
    lk_called = lk_released = lk_allocations = lk_fail_allocation = 0;
    g_sv_wrap_mode = SV_WRAP_LOOKUP;

    lk_address_codec();
    enum { N = 12000, DISTINCT = 997 };
    struct addrinfo *nodes = __real_calloc(N, sizeof(*nodes));
    struct sockaddr_in *ip = __real_calloc(N, sizeof(*ip));
    CHECK(nodes && ip);
    for (unsigned i = 0; i < N; ++i) {
        uint32_t value = (i * 389) % DISTINCT;
        ip[i] = (struct sockaddr_in){.sin_family = AF_INET,
                                     .sin_port = htons(6600),
                                     .sin_addr.s_addr = htonl(0x7f000000u | value)};
        nodes[i] = (struct addrinfo){.ai_family = AF_INET,
                                     .ai_socktype = SOCK_STREAM,
                                     .ai_protocol = IPPROTO_TCP,
                                     .ai_addrlen = sizeof(*ip),
                                     .ai_addr = (void *)&ip[i],
                                     .ai_next = i + 1 < N ? &nodes[i + 1] : nullptr};
    }
    lk_answers = nodes;
    lk_expected_name = "example.test";
    struct gb_lookup_reply result = {};
    int gai = 123;
    CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 1 << 20,
                    GB_LOOKUP_HEADER + DISTINCT * GB_IP_ADDRESS_BYTES, &result, &gai) == 0);
    CHECK(!gai && lk_called == 1 && lk_released == 1 &&
          result.length == GB_LOOKUP_HEADER + DISTINCT * GB_IP_ADDRESS_BYTES &&
          gb_get_u32(result.bytes) == result.length - 4 && !gb_get_u32(result.bytes + 4) &&
          !gb_get_u32(result.bytes + 8) && gb_get_u32(result.bytes + 12) == DISTINCT);
    for (unsigned i = 0; i < DISTINCT; ++i) {
        const uint8_t *p = result.bytes + GB_LOOKUP_HEADER + i * GB_IP_ADDRESS_BYTES;
        uint32_t value = (i * 389) % DISTINCT;
        CHECK(p[0] == 4 && p[2] == 25 && p[3] == 200 && p[12] == 127 && !p[13] &&
              p[14] == value / 256 && p[15] == value % 256);
        struct sockaddr_storage address;
        socklen_t length;
        CHECK(gb_ip_address_decode((struct gb_bytes){p, GB_IP_ADDRESS_BYTES}, &address, &length) ==
                  0 &&
              length == sizeof(*ip));
        for (unsigned j = 16; j < GB_IP_ADDRESS_BYTES; ++j)
            CHECK(!p[j]);
    }
    gb_lookup_destroy(&result);
    nodes[0].ai_next = nullptr;
    const struct {
        const char *input, *ascii;
    } names[] = {{"bücher.example", "xn--bcher-kva.example"},
                 {"bu\xcc\x88"
                  "cher.example",
                  "xn--bcher-kva.example"},
                 {"faß.example", "xn--fa-hia.example"},
                 {"fe80::1%lo", "fe80::1%lo"},
                 {"fe80::1%réseau", "fe80::1%réseau"},
                 {"my_host", "my_host"},
                 {"example.test.", "example.test."}};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        lk_expected_name = names[i].ascii;
        CHECK(gb_lookup((struct gb_bytes){(const uint8_t *)names[i].input,
                                          (uint32_t)strlen(names[i].input)},
                        6600, 4096, 44, &result, &gai) == 0);
        gb_lookup_destroy(&result);
    }
    lk_expected_name = "example.test";
    for (unsigned failure = 1; failure <= 2; ++failure) {
        lk_allocations = 0;
        lk_fail_allocation = failure;
        CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 4096, 44, &result, &gai) ==
                  -ENOMEM &&
              !result.bytes);
    }
    lk_fail_allocation = 0;
    CHECK(gb_lookup(GB_BYTES_LITERAL("x\0y"), 6600, 4096, 44, &result, &gai) == -EINVAL);
    CHECK(gb_lookup(GB_BYTES_LITERAL("\xc0\x80"), 6600, 4096, 44, &result, &gai) == -EILSEQ);
    CHECK(gb_lookup(GB_BYTES_LITERAL("fe80::1%\xc0\x80"), 6600, 4096, 44, &result, &gai) ==
          -EILSEQ);
    CHECK(gb_lookup(GB_BYTES_LITERAL("\xe2\x80\x8b"), 6600, 4096, 44, &result, &gai) == -EILSEQ);
    CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 1, 44, &result, &gai) == -ENOSPC);
    CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 4096, 43, &result, &gai) == -ENOSPC);
    const struct {
        int gai, system, result;
    } failures[] = {{EAI_AGAIN, 0, -EAGAIN},       {EAI_NONAME, 0, -ENOENT},
                    {EAI_SYSTEM, EACCES, -EACCES}, {EAI_SYSTEM, 0, -EIO},
                    {EAI_MEMORY, 0, -ENOMEM},      {EAI_FAIL, 0, -EIO}};
    for (unsigned i = 0; i < sizeof(failures) / sizeof(*failures); ++i) {
        lk_injected_error = failures[i].gai;
        lk_injected_errno = failures[i].system;
        CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 4096, 44, &result, &gai) ==
                  failures[i].result &&
              gai == failures[i].gai && !result.bytes);
    }
    lk_injected_error = 0;
    struct addrinfo original = nodes[0];
    for (unsigned mode = 0; mode < 5; ++mode) {
        nodes[0] = original;
        if (mode == 0)
            nodes[0].ai_protocol = IPPROTO_UDP;
        if (mode == 1)
            nodes[0].ai_socktype = SOCK_DGRAM;
        if (mode == 2)
            nodes[0].ai_addr = nullptr;
        if (mode == 3)
            nodes[0].ai_addrlen = 1;
        if (mode == 4)
            nodes[0].ai_family = AF_INET6;
        CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 4096, 44, &result, &gai) ==
                  -EPROTO &&
              !result.bytes);
    }
    nodes[0] = original;
    ip[0].sin_port = htons(6601);
    CHECK(gb_lookup(GB_BYTES_LITERAL("example.test"), 6600, 4096, 44, &result, &gai) == -EPROTO &&
          !result.bytes);
    __real_free(ip);
    __real_free(nodes);
    g_sv_wrap_mode = SV_WRAP_NONE;
    puts("lookup: canonical IPv6 scope/flow, stable large deduplication, NSS hints/names, IDNA "
         "normalization, allocation/size rejection and resolver errors passed");
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--space") == 0)
        return blk_space_recovery(argv[2]);
    if (argc == 2 && strcmp(argv[1], "--isolated-vm-clock-steps") == 0)
        return run_clock_step(argc, argv);
    CHECK(argc == 1);

    run_service_basic();
    run_service_owner();
    run_service_credit();
    run_service_lifecycle();
    run_service_buffer();
    run_block_service();
    run_asset_service();
    run_stream_basic();
    run_stream_fault();
    run_service_stream();
    run_service_stream_fault();
    run_clock_queue();
    run_service_clock();
    run_pacing();
    run_model_pacing();
    run_frame_plans();
    run_dial();
    run_dial_fault();
    run_resolver_service();
    run_resolver_service_fault();
    run_lookup();
    return 0;
}
