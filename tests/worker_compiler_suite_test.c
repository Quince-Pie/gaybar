#include "artifact/artifact.h"
#include "artifact/cache.h"
#include "compiler/cpu.h"
#include "compiler/host_cpu.h"
#include "reactor/dispatch.h"
#include "reactor/reactor.h"
#include "source/content.h"
#include "support.h"
#include "system/affinity.h"
#include "worker/channel.h"
#include "worker/rights.h"
#include "worker/runtime.h"
#include "worker/supervisor_internal.h"
#include "worker/wire.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

/* ==========================================================================
 * Linker --wrap declarations & fault-injection state
 * ========================================================================== */

extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_realloc(void *p, size_t size);
extern int __real_fcntl(int fd, int cmd, ...);
extern int __real_pidfd_spawn(int *pidfd, const char *executable,
                              const posix_spawn_file_actions_t *actions,
                              const posix_spawnattr_t *attributes, char *const arguments[],
                              char *const environment[]);
extern int __real_renameat(int old_dir, const char *old_name, int new_dir, const char *new_name);
extern int __real_unlinkat(int directory, const char *name, int flags);
extern int __real_fsync(int fd);
extern ssize_t __real_pwrite(int fd, const void *bytes, size_t length, off_t offset);
extern ssize_t __real_sendmsg(int fd, const struct msghdr *message, int flags);
extern ssize_t __real_recvmsg(int fd, struct msghdr *message, int flags);
extern int __real_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd,
                                          gb_source *out);
extern int __real_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source,
                                   uint32_t events, bool multishot, void *context, gb_ticket *out);
extern int __real_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t when, void *context,
                                gb_ticket *out);
extern int __real_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                                enum gb_io_kind kind, void *buffer, uint32_t length,
                                uint64_t offset, uint32_t flags, void *context, gb_ticket *out);
extern int __real_gb_reactor_message(struct gb_reactor *r, uint64_t owner, gb_source source,
                                     enum gb_io_kind kind, struct msghdr *message, uint32_t flags,
                                     void *context, gb_ticket *out);
extern int __real_gb_reactor_reschedule(struct gb_reactor *r, uint64_t owner, gb_ticket ticket,
                                        uint64_t when);
extern int __real_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target,
                                    void *context, gb_ticket *out);
extern int __real_sched_getaffinity(pid_t pid, size_t bytes, cpu_set_t *mask);
extern int __real_sched_setaffinity(pid_t pid, size_t bytes, const cpu_set_t *mask);
extern int __real_sched_getcpu(void);
extern struct gb_host_cpu *__real_gb_host_cpu_probe(void);
extern void __real_gb_host_cpu_free(struct gb_host_cpu *cpu);

/* supervisor_fault_test state */
static thread_local bool sf_active, sf_pause_alloc;
static thread_local unsigned sf_fail_at, sf_calls;
static thread_local bool sf_fired;

static bool sf_fault(void)
{
    if (++sf_calls != sf_fail_at)
        return false;
    sf_fired = true;
    return true;
}

/* worker_resource_fault_test state */
enum wrf_fault_kind { WRF_NONE, WRF_ALLOCATION, WRF_DUPLICATION, WRF_DEADLINE, WRF_SUBMISSION };
static thread_local enum wrf_fault_kind wrf_fault;
static thread_local bool wrf_fired;

/* worker_input_cursor_test state */
static thread_local bool wic_active;
static const uint8_t *wic_expected_stream;
static size_t wic_expected_length, wic_acknowledged, wic_offered;
static unsigned wic_messages;
static struct msghdr *wic_last_message;
static int wic_expected_right = -1;

/* send_resource_test & receive_resource_test state */
static thread_local bool sr_active, rr_active;
static unsigned sr_sends, rr_receives;

/* cache_fault_test state */
static thread_local bool cf_active;
static bool cf_pause_rename, cf_short_writes, cf_pause_restore, cf_pause_eviction;
static int cf_notify_fd = -1;
static unsigned cf_fail_sync, cf_sync_calls, cf_fail_write, cf_write_calls;

/* cpu_profile_test state */
static thread_local bool cp_active;
static alignas(cpu_set_t) unsigned char cp_mask_active[512];
static unsigned cp_get_calls;
static int cp_current_cpu, cp_mode;
static bool cp_fail_second, cp_migrate;

void *__wrap_malloc(size_t size);
void *__wrap_malloc(size_t size)
{
    if (sf_active && !sf_pause_alloc && sf_fault())
        return nullptr;
    return __real_malloc(size);
}

void *__wrap_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size)
{
    if (sf_active && !sf_pause_alloc && sf_fault())
        return nullptr;
    return __real_calloc(count, size);
}

void *__wrap_realloc(void *p, size_t size);
void *__wrap_realloc(void *p, size_t size)
{
    if (wrf_fault == WRF_ALLOCATION && !wrf_fired) {
        wrf_fired = true;
        return nullptr;
    }
    if (sf_active && !sf_pause_alloc && sf_fault())
        return nullptr;
    return __real_realloc(p, size);
}

int __wrap_fcntl(int fd, int cmd, ...);
int __wrap_fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    intptr_t arg = va_arg(ap, intptr_t);
    va_end(ap);
    if (wrf_fault == WRF_DUPLICATION && cmd == F_DUPFD_CLOEXEC && !wrf_fired) {
        wrf_fired = true;
        errno = EMFILE;
        return -1;
    }
    return __real_fcntl(fd, cmd, arg);
}

int __wrap_pidfd_spawn(int *pidfd, const char *executable,
                       const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attributes, char *const arguments[],
                       char *const environment[]);
int __wrap_pidfd_spawn(int *pidfd, const char *executable,
                       const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attributes, char *const arguments[],
                       char *const environment[])
{
    if (sf_active && sf_fault())
        return ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int r = __real_pidfd_spawn(pidfd, executable, actions, attributes, arguments, environment);
    sf_pause_alloc = saved;
    return r;
}

int __wrap_renameat(int old_dir, const char *old_name, int new_dir, const char *new_name);
int __wrap_renameat(int old_dir, const char *old_name, int new_dir, const char *new_name)
{
    if (cf_active && cf_pause_rename)
        CHECK(write(cf_notify_fd, "p", 1) == 1 && raise(SIGSTOP) == 0);
    return __real_renameat(old_dir, old_name, new_dir, new_name);
}

int __wrap_unlinkat(int directory, const char *name, int flags);
int __wrap_unlinkat(int directory, const char *name, int flags)
{
    if (cf_pause_eviction) {
        cf_pause_eviction = false;
        CHECK(raise(SIGSTOP) == 0);
    }
    return __real_unlinkat(directory, name, flags);
}

int __wrap_fsync(int fd);
int __wrap_fsync(int fd)
{
    if (cf_active && cf_fail_sync && ++cf_sync_calls == cf_fail_sync) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

ssize_t __wrap_pwrite(int fd, const void *bytes, size_t length, off_t offset);
ssize_t __wrap_pwrite(int fd, const void *bytes, size_t length, off_t offset)
{
    if (cf_pause_restore) {
        cf_pause_restore = false;
        CHECK(raise(SIGSTOP) == 0);
    }
    if (cf_active) {
        if (cf_fail_write && ++cf_write_calls == cf_fail_write) {
            errno = ENOSPC;
            return -1;
        }
        if (cf_short_writes && length > 257)
            length = 257;
    }
    return __real_pwrite(fd, bytes, length, offset);
}

ssize_t __wrap_sendmsg(int fd, const struct msghdr *message, int flags);
ssize_t __wrap_sendmsg(int fd, const struct msghdr *message, int flags)
{
    if (sr_active) {
        if (!sr_sends++) {
            errno = EINTR;
            return -1;
        }
        CHECK(sr_sends == 2 && message->msg_iovlen == 1);
        struct msghdr short_message = *message;
        struct iovec vector = *message->msg_iov;
        vector.iov_len = 1;
        short_message.msg_iov = &vector;
        return __real_sendmsg(fd, &short_message, flags);
    }
    return __real_sendmsg(fd, message, flags);
}

ssize_t __wrap_recvmsg(int fd, struct msghdr *message, int flags);
ssize_t __wrap_recvmsg(int fd, struct msghdr *message, int flags)
{
    if (rr_active) {
        if (!rr_receives++) {
            errno = EINTR;
            return -1;
        }
        message->msg_iov->iov_len = 1;
        return __real_recvmsg(fd, message, flags);
    }
    return __real_recvmsg(fd, message, flags);
}

int __wrap_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out);
int __wrap_gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *out)
{
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_source_adopt(r, owner, fd, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multishot, void *context, gb_ticket *out);
int __wrap_gb_reactor_watch(struct gb_reactor *r, uint64_t owner, gb_source source, uint32_t events,
                            bool multishot, void *context, gb_ticket *out)
{
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_watch(r, owner, source, events, multishot, context, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t when, void *context,
                         gb_ticket *out);
int __wrap_gb_reactor_at(struct gb_reactor *r, uint64_t owner, uint64_t when, void *context,
                         gb_ticket *out)
{
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_at(r, owner, when, context, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                         enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                         uint32_t flags, void *context, gb_ticket *out);
int __wrap_gb_reactor_io(struct gb_reactor *r, uint64_t owner, gb_source source,
                         enum gb_io_kind kind, void *buffer, uint32_t length, uint64_t offset,
                         uint32_t flags, void *context, gb_ticket *out)
{
    if (wic_active) {
        CHECK(r && owner == 7 && source == 9 && kind == GB_IO_SEND && !offset &&
              flags == MSG_NOSIGNAL && context && length && length <= 65536 &&
              length <= wic_expected_length - wic_acknowledged &&
              !memcmp(buffer, wic_expected_stream + wic_acknowledged, length));
        wic_offered = length;
        wic_last_message = nullptr;
        *out = ++wic_messages;
        return 0;
    }
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res =
        __real_gb_reactor_io(r, owner, source, kind, buffer, length, offset, flags, context, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_message(struct gb_reactor *r, uint64_t owner, gb_source source,
                              enum gb_io_kind kind, struct msghdr *message, uint32_t flags,
                              void *context, gb_ticket *out);
int __wrap_gb_reactor_message(struct gb_reactor *r, uint64_t owner, gb_source source,
                              enum gb_io_kind kind, struct msghdr *message, uint32_t flags,
                              void *context, gb_ticket *out)
{
    if (wic_active) {
        CHECK(r && owner == 7 && source == 9 && kind == GB_IO_SENDMSG && !flags && context);
        CHECK(message->msg_iovlen && message->msg_iovlen <= 1024);
        if (wic_expected_right >= 0) {
            struct cmsghdr *c = CMSG_FIRSTHDR(message);
            int descriptor;
            CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
                  c->cmsg_len == CMSG_LEN(sizeof(descriptor)));
            memcpy(&descriptor, CMSG_DATA(c), sizeof(descriptor));
            CHECK(descriptor == wic_expected_right && !CMSG_NXTHDR(message, c));
        } else
            CHECK(!message->msg_controllen);
        size_t position = wic_acknowledged;
        for (size_t i = 0; i < message->msg_iovlen; ++i) {
            const struct iovec *v = &message->msg_iov[i];
            CHECK(v->iov_len && v->iov_len <= wic_expected_length - position &&
                  !memcmp(v->iov_base, wic_expected_stream + position, v->iov_len));
            position += v->iov_len;
        }
        wic_offered = position - wic_acknowledged;
        CHECK(wic_offered && wic_offered <= 65536);
        wic_last_message = message;
        *out = ++wic_messages;
        return 0;
    }
    if (wrf_fault == WRF_SUBMISSION && kind == GB_IO_SENDMSG && message->msg_controllen &&
        !wrf_fired) {
        wrf_fired = true;
        return -ENOMEM;
    }
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_message(r, owner, source, kind, message, flags, context, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_reschedule(struct gb_reactor *r, uint64_t owner, gb_ticket ticket,
                                 uint64_t when);
int __wrap_gb_reactor_reschedule(struct gb_reactor *r, uint64_t owner, gb_ticket ticket,
                                 uint64_t when)
{
    if (wrf_fault == WRF_DEADLINE && !wrf_fired) {
        wrf_fired = true;
        return -ENOMEM;
    }
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_reschedule(r, owner, ticket, when);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out);
int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out)
{
    if (sf_active && sf_fault())
        return -ENOMEM;
    bool saved = sf_pause_alloc;
    sf_pause_alloc = true;
    int res = __real_gb_reactor_cancel(r, owner, target, context, out);
    sf_pause_alloc = saved;
    return res;
}

int __wrap_sched_getaffinity(pid_t pid, size_t bytes, cpu_set_t *mask);
int __wrap_sched_getaffinity(pid_t pid, size_t bytes, cpu_set_t *mask)
{
    if (!cp_active)
        return __real_sched_getaffinity(pid, bytes, mask);
    CHECK(pid == 0);
    ++cp_get_calls;
    if (bytes < sizeof(cp_mask_active)) {
        errno = EINVAL;
        return -1;
    }
    memset(mask, 0, bytes);
    memcpy(mask, cp_mask_active, sizeof(cp_mask_active));
    return 0;
}

int __wrap_sched_setaffinity(pid_t pid, size_t bytes, const cpu_set_t *mask);
int __wrap_sched_setaffinity(pid_t pid, size_t bytes, const cpu_set_t *mask)
{
    if (!cp_active)
        return __real_sched_setaffinity(pid, bytes, mask);
    CHECK(pid == 0 && bytes >= sizeof(cp_mask_active));
    if (cp_fail_second && CPU_COUNT_S(bytes, mask) == 1 && CPU_ISSET_S(1031, bytes, mask)) {
        errno = ENODEV;
        return -1;
    }
    memcpy(cp_mask_active, mask, sizeof(cp_mask_active));
    for (size_t i = 0; i < sizeof(cp_mask_active) * 8; ++i)
        if (CPU_ISSET_S(i, bytes, mask)) {
            cp_current_cpu = (int)i;
            break;
        }
    return 0;
}

int __wrap_sched_getcpu(void);
int __wrap_sched_getcpu(void)
{
    if (!cp_active)
        return __real_sched_getcpu();
    return cp_current_cpu;
}

struct gb_host_cpu *__wrap_gb_host_cpu_probe(void);
struct gb_host_cpu *__wrap_gb_host_cpu_probe(void)
{
    if (!cp_active)
        return __real_gb_host_cpu_probe();
    if (cp_mode == 3 && cp_current_cpu == 1031) {
        errno = EPROTO;
        return nullptr;
    }
    struct gb_host_cpu *cpu = __real_calloc(1, sizeof(*cpu) + 4 * sizeof(struct gb_host_feature));
    CHECK(cpu);
    cpu->name = (cp_mode == 1 || cp_mode == 2) && cp_current_cpu == 1031 ? "small" : "test-cpu";
    cpu->features = (void *)(cpu + 1);
    cpu->count = 4;
    cpu->features[0] = (struct gb_host_feature){"avx2", 4, true};
    cpu->features[1] = (struct gb_host_feature){"avx512f", 7, false};
    cpu->features[2] = (struct gb_host_feature){"bmi2", 4, true};
    cpu->features[3] = (struct gb_host_feature){"sse2", 4, true};
    if (cp_mode == 1 && cp_current_cpu == 1031)
        cpu->features[0].enabled = false;
    if (cp_mode == 1 && cp_current_cpu == 2047)
        cpu->features[2].enabled = false;
    if (cp_migrate)
        cp_current_cpu = 7;
    return cpu;
}

void __wrap_gb_host_cpu_free(struct gb_host_cpu *cpu);
void __wrap_gb_host_cpu_free(struct gb_host_cpu *cpu)
{
    if (!cp_active) {
        __real_gb_host_cpu_free(cpu);
        return;
    }
    free(cpu);
}

static unsigned wc_descriptors(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned count = 0;
    while (readdir(d))
        ++count;
    CHECK(closedir(d) == 0);
    return count;
}

/* ==========================================================================
 * 1. host_cpu_test
 * ========================================================================== */

static void hcpu_valid(const struct gb_host_cpu *cpu)
{
    CHECK(cpu && cpu->name && cpu->name[0] && cpu->features && cpu->count);
    bool baseline = false;
    for (uint32_t i = 0; i < cpu->count; ++i) {
        const struct gb_host_feature *feature = &cpu->features[i];
        CHECK(feature->name && feature->length && strlen(feature->name) == feature->length);
        if (i)
            CHECK(strcmp(cpu->features[i - 1].name, feature->name) < 0);
#if defined(__x86_64__)
        if (!strcmp(feature->name, "sse2"))
            baseline = feature->enabled;
#elif defined(__aarch64__)
        if (!strcmp(feature->name, "neon"))
            baseline = feature->enabled;
#endif
    }
    CHECK(baseline);
}

static void run_host_cpu(void)
{
    struct gb_host_cpu *first = gb_host_cpu_probe(), *second = gb_host_cpu_probe();
    hcpu_valid(first);
    hcpu_valid(second);
    CHECK(first != second);
    bool saved = second->features[0].enabled;
    first->features[0].enabled = !first->features[0].enabled;
    CHECK(second->features[0].enabled == saved);
    gb_host_cpu_free(first);
    hcpu_valid(second);
    gb_host_cpu_free(second);
    gb_host_cpu_free(nullptr);
    char *triple = gb_host_target_triple();
    CHECK(triple && strchr(triple, '-'));
    free(triple);
}

/* ==========================================================================
 * 2. cpu_profile_test
 * ========================================================================== */

static void cp_reset(int new_mode)
{
    cp_mode = new_mode;
    cp_get_calls = 0;
    cp_fail_second = false;
    cp_migrate = false;
    CPU_ZERO_S(sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active);
    CPU_SET_S(3, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active);
    CPU_SET_S(1031, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active);
    CPU_SET_S(2047, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active);
    cp_current_cpu = 3;
}

static void cp_restored(void)
{
    CHECK(CPU_COUNT_S(sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active) == 3);
    CHECK(CPU_ISSET_S(3, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active));
    CHECK(CPU_ISSET_S(1031, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active));
    CHECK(CPU_ISSET_S(2047, sizeof(cp_mask_active), (cpu_set_t *)cp_mask_active));
}

static void run_cpu_profile(void)
{
    cp_active = true;
    for (int scenario = 0; scenario < 3; ++scenario) {
        cp_reset(scenario);
        struct gb_cpu_profile profile;
        CHECK(gb_cpu_profile_create(&profile) == 0);
        CHECK(cp_get_calls == 3 && profile.count == 3 && profile.cpus[0] == 3 &&
              profile.cpus[1] == 1031 && profile.cpus[2] == 2047);
        if (scenario == 1) {
            CHECK(!strcmp(profile.name, "generic") && !strcmp(profile.features, "+sse2"));
        } else if (scenario == 2) {
            CHECK(!strcmp(profile.name, "generic") &&
                  !strcmp(profile.features, "+avx2,+bmi2,+sse2"));
        } else {
#if defined(__aarch64__)
            CHECK(!strcmp(profile.name, "generic") &&
                  !strcmp(profile.features, "+avx2,+bmi2,+sse2"));
#else
            CHECK(!strcmp(profile.name, "test-cpu") &&
                  !strcmp(profile.features, "+avx2,-avx512f,+bmi2,+sse2"));
#endif
        }
        cp_restored();
        gb_cpu_profile_free(&profile);
    }
    cp_reset(3);
    struct gb_cpu_profile profile;
    CHECK(gb_cpu_profile_create(&profile) == -EPROTO && !profile.cpus && !profile.name);
    cp_restored();
    cp_reset(0);
    cp_fail_second = true;
    CHECK(gb_cpu_profile_create(&profile) == -ENODEV && !profile.cpus);
    cp_restored();
    cp_reset(0);
    cp_migrate = true;
    CHECK(gb_cpu_profile_create(&profile) == -EAGAIN && !profile.cpus);
    cp_restored();
    cp_reset(0);
    uint8_t domain[12];
    gb_put_u32(domain, 3);
    gb_put_u32(domain + 4, 1031);
    gb_put_u32(domain + 8, 2047);
    CHECK(gb_affinity_check_domain(domain, 3) == 0);
    cp_restored();
    CHECK(gb_affinity_check_domain(domain, 2) == -EXDEV);
    cp_restored();
    gb_put_u32(domain + 4, 3);
    gb_put_u32(domain + 8, 3);
    CHECK(gb_affinity_check_domain(domain, 3) == -EINVAL);
    cp_restored();
    cp_active = false;
}

/* ==========================================================================
 * 3. artifact_test
 * ========================================================================== */

static int art_memfd(void)
{
    int fd =
        memfd_create("gaybar-artifact-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0);
    return fd;
}

static void run_artifact(void)
{
    static const uint8_t abc_sha256[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
                                           0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                                           0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
                                           0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    struct gb_artifact_span spans[] = {{"a", 1}, {"bc", 2}};
    uint8_t digest[32];
    CHECK(gb_artifact_hash(spans, 2, digest) == 0 && !memcmp(digest, abc_sha256, 32));
    struct gb_artifact_identity identity, changed;
    static const uint8_t policy[] = {1, 0, 0, 0, 0, 0, 0, 0, 'p', 'o', 'l', 'i', 'c', 'y'};
    static const uint8_t source[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    static const uint8_t code[] = {0, 'a', 'o', 't', 6, 0, 0, 0, 42, 11, 18, 99};
    CHECK(gb_artifact_identity("runtime A", source, sizeof(source), policy, sizeof(policy),
                               &identity) == 0);
    CHECK(gb_artifact_identity("runtime B", source, sizeof(source), policy, sizeof(policy),
                               &changed) == 0);
    CHECK(memcmp(identity.key, changed.key, 32));
    CHECK(gb_artifact_identity("runtime A", source, sizeof(source), policy, sizeof(policy) - 1,
                               &changed) == 0);
    CHECK(memcmp(identity.key, changed.key, 32));
    struct gb_wasm_requirements requirements = {1, 4, GB_WASM_CAP_MONOTONIC};
    int fd = art_memfd();
    CHECK(gb_artifact_write(fd, &identity, &requirements, policy, sizeof(policy), code,
                            sizeof(code)) == 0);
    CHECK(write(fd, "x", 1) == -1 && errno == EPERM);
    CHECK(ftruncate(fd, 1) == -1 && errno == EPERM);
    CHECK(mmap(nullptr, 4096, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    struct gb_artifact_mapping mapping;
    uint8_t wrong_runtime[32] = {};
    CHECK(gb_artifact_map_trusted(fd, wrong_runtime, &mapping) == -ESTALE && !mapping.address);
    CHECK(gb_artifact_map_trusted(fd, identity.runtime, &mapping) == 0);
    CHECK(mapping.view.requirements.initial_pages == 1 &&
          mapping.view.requirements.maximum_pages == 4);
    CHECK(mapping.view.requirements.capabilities == GB_WASM_CAP_MONOTONIC);
    CHECK(mapping.view.code_length == sizeof(code) &&
          !memcmp(mapping.view.code, code, sizeof(code)));
    struct gb_artifact_view view;
    CHECK(gb_artifact_verify(mapping.address, mapping.length, &identity, &view) == 0);
    uint8_t *copy = malloc(mapping.length + 1);
    CHECK(copy);
    memcpy(copy, mapping.address, mapping.length);
    for (size_t i = 0; i < mapping.length; ++i) {
        copy[i] ^= 1;
        CHECK(gb_artifact_verify(copy, mapping.length, &identity, &view) < 0 && !view.code &&
              !view.policy);
        copy[i] ^= 1;
    }
    for (size_t n = 0; n < mapping.length; ++n)
        CHECK(gb_artifact_verify(copy, n, &identity, &view) < 0 && !view.code);
    CHECK(gb_artifact_verify(copy, mapping.length + 1, &identity, &view) < 0);
    free(copy);
    char path[] = "/tmp/gaybar-cache-XXXXXX";
    CHECK(mkdtemp(path));
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0 && gb_cache_check_directory(directory) == 0);
    int restored = art_memfd();
    CHECK(gb_cache_restore(directory, &identity, restored) == 0);
    CHECK(gb_cache_publish(directory, &identity, fd) == 0);
    CHECK(gb_cache_restore(directory, &identity, restored) == 1);
    struct gb_artifact_mapping restored_mapping;
    CHECK(gb_artifact_map_trusted(restored, identity.runtime, &restored_mapping) == 0);
    CHECK(restored_mapping.length == mapping.length &&
          !memcmp(restored_mapping.address, mapping.address, mapping.length));
    gb_artifact_unmap(&restored_mapping);
    CHECK(close(restored) == 0);
    uint64_t removed;
    CHECK(gb_cache_recover(directory, &removed) == 0 && !removed);
    char name[69];
    gb_artifact_name(identity.key, name);
    int poisoned = openat(directory, name, O_WRONLY | O_CLOEXEC);
    CHECK(poisoned < 0 && errno == EACCES);
    CHECK(fchmodat(directory, name, 0600, 0) == 0);
    poisoned = openat(directory, name, O_WRONLY | O_CLOEXEC);
    CHECK(poisoned >= 0 && pwrite(poisoned, "x", 1, 0) == 1);
    CHECK(fchmod(poisoned, 0400) == 0 && close(poisoned) == 0);
    restored = art_memfd();
    CHECK(gb_cache_restore(directory, &identity, restored) == -ENOEXEC);
    struct stat info;
    CHECK(fstat(restored, &info) == 0 && !info.st_size);
    CHECK(gb_cache_publish(directory, &identity, fd) == 0);
    CHECK(gb_cache_restore(directory, &identity, restored) == 1 && close(restored) == 0);
    CHECK(fchmod(directory, 0755) == 0 && gb_cache_check_directory(directory) == -EPERM);
    CHECK(fchmod(directory, 0700) == 0);
    CHECK(unlinkat(directory, name, 0) == 0);
    CHECK(symlinkat("/dev/zero", directory, name) == 0);
    restored = art_memfd();
    CHECK(gb_cache_restore(directory, &identity, restored) == -ELOOP && close(restored) == 0);
    CHECK(gb_cache_publish(directory, &identity, fd) == 0);
    CHECK(unlinkat(directory, name, 0) == 0 && close(directory) == 0 && rmdir(path) == 0);
    CHECK(close(fd) == 0);
    CHECK(!memcmp(mapping.view.code, code, sizeof(code)));
    gb_artifact_unmap(&mapping);
}

/* ==========================================================================
 * 4. cache_fault_test
 * ========================================================================== */

static int cf_empty(void)
{
    int fd = memfd_create("cache-fault", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0);
    return fd;
}

static void cf_check_value(int directory, const struct gb_artifact_identity *identity,
                           uint8_t expected)
{
    int fd = cf_empty();
    CHECK(gb_cache_restore(directory, identity, fd) == 1);
    struct gb_artifact_mapping mapping;
    CHECK(gb_artifact_map_trusted(fd, identity->runtime, &mapping) == 0);
    CHECK(mapping.view.code[mapping.view.code_length - 1] == expected);
    gb_artifact_unmap(&mapping);
    CHECK(close(fd) == 0);
}

static void cf_wait_stopped(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) &&
          WSTOPSIG(status) == SIGSTOP);
}

static void cf_wait_success(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void cf_damage(int directory, const char *name)
{
    CHECK(fchmodat(directory, name, 0600, 0) == 0);
    int fd = openat(directory, name, O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0 && pwrite(fd, "bad!", 4, 0) == 4 && fchmod(fd, 0400) == 0 && close(fd) == 0);
}

static void cf_concurrent_replacement(int directory, const struct gb_artifact_identity *identity,
                                      const char *name, int before, int after)
{
    CHECK(gb_cache_publish(directory, identity, before) == 0);
    cf_damage(directory, name);
    pid_t reader = fork();
    CHECK(reader >= 0);
    if (!reader) {
        int destination = cf_empty();
        cf_pause_restore = true;
        struct stat info;
        _exit(!(gb_cache_restore(directory, identity, destination) == -ENOEXEC &&
                fstat(destination, &info) == 0 && info.st_size == 0));
    }
    cf_wait_stopped(reader);
    CHECK(gb_cache_publish(directory, identity, after) == 0 && kill(reader, SIGCONT) == 0);
    cf_wait_success(reader);
    cf_check_value(directory, identity, 99);

    pid_t evictor = fork();
    CHECK(evictor >= 0);
    if (!evictor) {
        cf_pause_eviction = true;
        uint64_t files, bytes;
        _exit(!(gb_cache_evict(directory, 0, nullptr, &files, &bytes) == 0 && files == 1));
    }
    cf_wait_stopped(evictor);
    /* Both a separate open and the inherited descriptor must conflict with the mutation. */
    int second = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(second >= 0 && flock(second, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK);
    CHECK(flock(directory, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK && close(second) == 0);
    pid_t publisher = fork();
    CHECK(publisher >= 0);
    if (!publisher)
        _exit(gb_cache_publish(directory, identity, before) != 0);
    CHECK(kill(evictor, SIGCONT) == 0);
    cf_wait_success(evictor);
    cf_wait_success(publisher);
    cf_check_value(directory, identity, 42);
    CHECK(unlinkat(directory, name, 0) == 0);
}

static void run_cache_fault(void)
{
    cf_active = true;
    cf_pause_rename = false;
    cf_short_writes = false;
    cf_fail_sync = cf_sync_calls = cf_fail_write = cf_write_calls = 0;

    char path[] = "/tmp/gaybar-cache-fault-XXXXXX";
    CHECK(mkdtemp(path));
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0);
    struct gb_artifact_identity identity;
    static const uint8_t policy[] = {1, 0, 0, 0, 0, 0, 0, 0};
    CHECK(gb_artifact_identity("runtime", "source", 6, policy, sizeof(policy), &identity) == 0);
    struct gb_wasm_requirements requirements = {1, 2, 0};
    uint32_t code_length = 131072;
    uint8_t *code = calloc(1, code_length);
    CHECK(code);
    memcpy(code, "\0aot\6\0\0\0", 8);
    code[code_length - 1] = 42;
    int before = cf_empty(), after = cf_empty();
    CHECK(gb_artifact_write(before, &identity, &requirements, policy, sizeof(policy), code,
                            code_length) == 0);
    code[code_length - 1] = 99;
    CHECK(gb_artifact_write(after, &identity, &requirements, policy, sizeof(policy), code,
                            code_length) == 0);
    free(code);
    CHECK(gb_cache_publish(directory, &identity, before) == 0);
    for (unsigned point = 1; point <= 2; ++point) {
        cf_fail_sync = point;
        cf_sync_calls = 0;
        CHECK(gb_cache_publish(directory, &identity, after) == -EIO);
        cf_fail_sync = 0;
        cf_check_value(directory, &identity, point == 1 ? 42 : 99);
        uint64_t removed;
        CHECK(gb_cache_recover(directory, &removed) == 0 && !removed);
        CHECK(gb_cache_publish(directory, &identity, before) == 0);
    }
    cf_short_writes = true;
    cf_fail_write = 5;
    cf_write_calls = 0;
    CHECK(gb_cache_publish(directory, &identity, after) == -ENOSPC);
    cf_fail_write = 0;
    cf_check_value(directory, &identity, 42);
    CHECK(gb_cache_publish(directory, &identity, after) == 0);
    cf_short_writes = false;
    cf_check_value(directory, &identity, 99);
    CHECK(gb_cache_publish(directory, &identity, before) == 0);
    for (unsigned killed = 0; killed < 2; ++killed) {
        int notifications[2];
        CHECK(pipe2(notifications, O_CLOEXEC) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(close(notifications[0]) == 0);
            cf_notify_fd = notifications[1];
            cf_pause_rename = true;
            int result = gb_cache_publish(directory, &identity, after);
            _exit(result ? 1 : 0);
        }
        CHECK(close(notifications[1]) == 0);
        char notification;
        CHECK(read(notifications[0], &notification, 1) == 1 && notification == 'p');
        CHECK(close(notifications[0]) == 0);
        int status;
        CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
        uint64_t removed;
        CHECK(gb_cache_recover(directory, &removed) == 0 && !removed);
        cf_check_value(directory, &identity, 42);
        CHECK(kill(child, killed ? SIGKILL : SIGCONT) == 0);
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(killed ? WIFSIGNALED(status) : WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(gb_cache_recover(directory, &removed) == 0 && removed == killed);
        cf_check_value(directory, &identity, killed ? 42 : 99);
        CHECK(gb_cache_publish(directory, &identity, before) == 0);
    }
    int unrelated =
        openat(directory, ".gb-tmp-unrelated", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0400);
    CHECK(unrelated >= 0 && close(unrelated) == 0);
    uint64_t removed;
    CHECK(gb_cache_recover(directory, &removed) == 0 && !removed);
    CHECK(unlinkat(directory, ".gb-tmp-unrelated", 0) == 0);
    struct gb_artifact_identity evicted_ids[4];
    int evicted_fds[4];
    uint8_t *evict_code = calloc(1, 4096);
    CHECK(evict_code);
    memcpy(evict_code, "\0aot\6\0\0\0", 8);
    uint64_t single_artifact_bytes = 0;
    for (unsigned i = 0; i < 4; ++i) {
        char src[16];
        int src_len = snprintf(src, sizeof(src), "source-%u", i);
        CHECK(src_len > 0 && gb_artifact_identity("runtime", src, (uint32_t)src_len, policy,
                                                  sizeof(policy), &evicted_ids[i]) == 0);
        evicted_fds[i] = cf_empty();
        evict_code[4095] = (uint8_t)(10 + i);
        CHECK(gb_artifact_write(evicted_fds[i], &evicted_ids[i], &requirements, policy,
                                sizeof(policy), evict_code, 4096) == 0);
        CHECK(gb_cache_publish(directory, &evicted_ids[i], evicted_fds[i]) == 0);
        char entry_name[69];
        gb_artifact_name(evicted_ids[i].key, entry_name);
        struct timespec stamps[2] = {{.tv_sec = 1'700'000'000 + (time_t)i * 10, .tv_nsec = 0},
                                     {.tv_sec = 1'700'000'000 + (time_t)i * 10, .tv_nsec = 0}};
        CHECK(utimensat(directory, entry_name, stamps, AT_SYMLINK_NOFOLLOW) == 0);
        struct stat st;
        CHECK(fstatat(directory, entry_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
        single_artifact_bytes = (uint64_t)st.st_size;
    }
    free(evict_code);
    cf_check_value(directory, &evicted_ids[0], 10);
    char name[69];
    gb_artifact_name(identity.key, name);
    CHECK(unlinkat(directory, name, 0) == 0);
    uint64_t removed_files = 99, removed_bytes = 99;
    CHECK(gb_cache_evict(directory, single_artifact_bytes * 4, nullptr, &removed_files,
                         &removed_bytes) == 0 &&
          !removed_files && !removed_bytes);
    CHECK(gb_cache_evict(directory, single_artifact_bytes * 2, &evicted_ids[1], &removed_files,
                         &removed_bytes) == 0 &&
          removed_files == 2 && removed_bytes == single_artifact_bytes * 2);
    cf_check_value(directory, &evicted_ids[0], 10);
    cf_check_value(directory, &evicted_ids[1], 11);
    int probe = cf_empty();
    CHECK(gb_cache_restore(directory, &evicted_ids[2], probe) == 0 &&
          gb_cache_restore(directory, &evicted_ids[3], probe) == 0 && close(probe) == 0);
    CHECK(gb_cache_evict(directory, 0, nullptr, &removed_files, &removed_bytes) == 0 &&
          removed_files == 2 && removed_bytes == single_artifact_bytes * 2);
    cf_active = false;
    CHECK(gb_cache_publish(directory, &identity, before) == 0);
    cf_damage(directory, name);
    probe = cf_empty();
    CHECK(gb_cache_restore(directory, &identity, probe) == -ENOEXEC);
    struct stat gone_st;
    CHECK(fstatat(directory, name, &gone_st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    CHECK(gb_cache_restore(directory, &identity, probe) == 0 && close(probe) == 0);
    cf_concurrent_replacement(directory, &identity, name, before, after);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(close(evicted_fds[i]) == 0);
    CHECK(close(directory) == 0 && rmdir(path) == 0);
    CHECK(close(before) == 0 && close(after) == 0);
}

/* ==========================================================================
 * 5. send_resource_test, 6. receive_resource_test, 7. message_test
 * ========================================================================== */

static void run_send_resource(void)
{
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    int file =
        memfd_create("send-resource-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(file >= 0 && write(file, "sealed", 6) == 6 &&
          fcntl(file, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(pair[1]) == 0 && dup2(pair[0], 3) == 3);
        if (pair[0] != 3)
            CHECK(close(pair[0]) == 0);
        sr_sends = 0;
        sr_active = true;
        struct gb_worker_header header = {.type = GB_WORKER_RESOURCE, .epoch = 7, .sequence = 3};
        const uint8_t body[] = {1, 0, 0, 0, 'x'};
        CHECK(gb_child_reply_resource(&header, body, sizeof(body), file) == 0 && sr_sends == 2);
        sr_active = false;
        CHECK(close(file) == 0);
        _Exit(0);
    }
    CHECK(close(pair[0]) == 0 && close(file) == 0);
    uint8_t bytes[GB_WORKER_HEADER_BYTES + 5];
    uint32_t used = 0;
    int received = -1;
    while (used < sizeof(bytes)) {
        struct gb_rights_receiver receiver;
        gb_rights_prepare(&receiver, bytes + used, (uint32_t)sizeof(bytes) - used, received < 0);
        ssize_t n = recvmsg(pair[1], &receiver.message, MSG_CMSG_CLOEXEC);
        CHECK(n > 0 && (size_t)n <= sizeof(bytes) - used);
        int fd;
        CHECK(gb_rights_collect(&receiver, (int32_t)n, &fd) == 0);
        if (fd >= 0) {
            CHECK(received == -1);
            received = fd;
        }
        used += (uint32_t)n;
    }
    struct gb_worker_header header;
    CHECK(gb_worker_decode(bytes, &header) == 0 && header.type == GB_WORKER_RESOURCE &&
          header.epoch == 7 && header.sequence == 3 && header.length == 5 &&
          bytes[sizeof(bytes) - 1] == 'x');
    char data[6];
    CHECK(received >= 0 && (fcntl(received, F_GETFD) & FD_CLOEXEC) &&
          pread(received, data, sizeof(data), 0) == sizeof(data) && !memcmp(data, "sealed", 6));
    CHECK(close(received) == 0 && close(pair[1]) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void rr_send_part(int socket, const void *bytes, size_t size, int fd, unsigned copies)
{
    alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))] = {};
    struct iovec vector = {(void *)bytes, size};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    if (copies) {
        message.msg_control = control;
        message.msg_controllen = CMSG_SPACE(copies * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(copies * sizeof(int));
        for (unsigned i = 0; i < copies; ++i)
            memcpy(CMSG_DATA(c) + i * sizeof(int), &fd, sizeof(fd));
    }
    CHECK(sendmsg(socket, &message, MSG_NOSIGNAL) == (ssize_t)size);
}

static void rr_scenario(unsigned scenario)
{
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    int fd = memfd_create("incoming-resource", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4);
    rr_send_part(pair[1], "he", 2, fd,
                 scenario == 1   ? 2
                 : scenario == 2 ? 4
                 : scenario == 5 ? 0
                                 : 1);
    if (scenario != 4)
        rr_send_part(pair[1], "ad", 2, fd, scenario >= 5 ? 1 : 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(pair[1]) == 0 && close(fd) == 0 && dup2(pair[0], 3) == 3);
        if (pair[0] != 3)
            CHECK(close(pair[0]) == 0);
        unsigned before = wc_descriptors();
        uint8_t bytes[4];
        int resource = 999;
        rr_receives = 0;
        rr_active = true;
        int r =
            gb_child_receive_resource(bytes, sizeof(bytes), scenario == 3 ? nullptr : &resource);
        rr_active = false;
        if (scenario == 0 || scenario == 5) {
            CHECK(r == 0 && resource >= 0 && (fcntl(resource, F_GETFD) & FD_CLOEXEC) &&
                  !memcmp(bytes, "head", 4));
            uint8_t content[4];
            CHECK(pread(resource, content, sizeof(content), 0) == 4 && !memcmp(content, "data", 4));
            CHECK(close(resource) == 0);
        } else {
            CHECK(r < 0 && (scenario == 3 || resource == -1));
            if (scenario == 4)
                CHECK(r == -ECONNRESET);
        }
        CHECK(wc_descriptors() == before);
        _Exit(0);
    }
    CHECK(close(pair[0]) == 0);
    CHECK(close(pair[1]) == 0 && close(fd) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void run_receive_resource(void)
{
    unsigned before = wc_descriptors();
    for (unsigned i = 0; i < 7; ++i)
        rr_scenario(i);
    CHECK(wc_descriptors() == before);
}

static struct gb_io_event msg_one(struct gb_reactor *r)
{
    struct gb_io_event event;
    size_t count;
    uint64_t end = test_deadline();
    do {
        CHECK(gb_reactor_poll(r, &event, 1, end, &count) == 0);
        CHECK(count || test_now() < end);
    } while (!count);
    return event;
}

static void msg_messages(bool zero)
{
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    gb_source sender, receiver;
    CHECK(gb_reactor_source_adopt(r, 1, pair[0], &sender) == 0 &&
          gb_reactor_source_adopt(r, 1, pair[1], &receiver) == 0);
    int file = memfd_create("message-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(file >= 0 && write(file, "lease", 5) == 5 &&
          fcntl(file, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0);
    if (zero)
        CHECK(close(0) == 0);
    unsigned before = wc_descriptors();
    for (unsigned rights = 1; rights <= 4; ++rights) {
        char bytes[2] = {};
        struct gb_rights_receiver receive;
        gb_rights_prepare(&receive, bytes, sizeof(bytes), true);
        struct iovec vectors[] = {{"ab", 2}, {"cd", 2}};
        alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))] = {};
        struct msghdr send = {.msg_iov = vectors,
                              .msg_iovlen = 2,
                              .msg_control = control,
                              .msg_controllen = CMSG_SPACE(rights * sizeof(int))};
        struct cmsghdr *c = CMSG_FIRSTHDR(&send);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(rights * sizeof(int));
        for (unsigned i = 0; i < rights; ++i)
            memcpy(CMSG_DATA(c) + i * sizeof(file), &file, sizeof(file));
        gb_ticket sent, received, ignored;
        CHECK(gb_reactor_message(r, 2, receiver, GB_IO_RECVMSG, &receive.message, 0, nullptr,
                                 &ignored) == -EPERM);
        CHECK(gb_reactor_message(r, 1, sender, GB_IO_SENDMSG, &send, MSG_ZEROCOPY, nullptr,
                                 &ignored) == -EOPNOTSUPP);
        CHECK(gb_reactor_message(r, 1, receiver, GB_IO_RECVMSG, &receive.message, 0, nullptr,
                                 &received) == 0);
        CHECK(gb_reactor_message(r, 1, sender, GB_IO_SENDMSG, &send, 0, nullptr, &sent) == 0);
        for (unsigned seen = 0; seen < 2; ++seen) {
            struct gb_io_event e = msg_one(r);
            CHECK(e.ticket == sent || e.ticket == received);
            CHECK(e.result == (e.ticket == sent ? 4 : 2));
            if (e.ticket == received) {
                int fd;
                int result = gb_rights_collect(&receive, e.result, &fd);
                if (rights == 1) {
                    CHECK(result == 0 && fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
                    CHECK(!zero || fd == 0);
                    char value[5];
                    CHECK(pread(fd, value, sizeof(value), 0) == sizeof(value) &&
                          !memcmp(value, "lease", 5));
                    CHECK(close(fd) == 0);
                } else
                    CHECK(result == (rights == 2 ? -EPROTO : -EMSGSIZE) && fd == -1);
                CHECK(gb_rights_collect(&receive, e.result, &fd) == (rights > 2 ? -EMSGSIZE : 0) &&
                      fd == -1);
                CHECK(!memcmp(bytes, "ab", 2));
            }
            CHECK(gb_reactor_retire(r, 1, e.ticket) == 0);
        }
        CHECK(recv(pair[1], bytes, 2, MSG_DONTWAIT) == 2 && !memcmp(bytes, "cd", 2));
        CHECK(wc_descriptors() == before);
    }
    int enabled = 1;
    CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, sizeof(enabled)) == 0);
    char pid_byte;
    struct gb_rights_receiver pid_message;
    gb_rights_prepare(&pid_message, &pid_byte, 1, true);
    gb_ticket pid_ticket;
    CHECK(gb_reactor_message(r, 1, receiver, GB_IO_RECVMSG, &pid_message.message, 0, nullptr,
                             &pid_ticket) == 0);
    CHECK(send(pair[0], "p", 1, MSG_NOSIGNAL) == 1);
    struct gb_io_event pid_event = msg_one(r);
    CHECK(pid_event.ticket == pid_ticket && pid_event.result == 1);
    int unexpected;
    CHECK(gb_rights_collect(&pid_message, pid_event.result, &unexpected) == -EPROTO &&
          unexpected == -1);
    CHECK(gb_reactor_retire(r, 1, pid_ticket) == 0 && wc_descriptors() == before);
    enabled = 0;
    CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, sizeof(enabled)) == 0);

    if (zero) {
        struct rlimit limit;
        CHECK(getrlimit(RLIMIT_NOFILE, &limit) == 0);
        struct rlimit tight = limit;
        tight.rlim_cur = limit.rlim_cur < 64 ? limit.rlim_cur : 64;
        CHECK(setrlimit(RLIMIT_NOFILE, &tight) == 0);
        int fillers[64];
        unsigned filled = 0;
        for (;;) {
            int copy = fcntl(file, F_DUPFD_CLOEXEC, 0);
            if (copy < 0) {
                CHECK(errno == EMFILE);
                break;
            }
            CHECK(filled < 64);
            fillers[filled++] = copy;
        }
        CHECK(filled && fillers[0] == 0 && close(fillers[0]) == 0);
        alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(2 * sizeof(int))] = {};
        struct iovec vector = {"r", 1};
        struct msghdr message = {.msg_iov = &vector,
                                 .msg_iovlen = 1,
                                 .msg_control = control,
                                 .msg_controllen = sizeof(control)};
        struct cmsghdr *c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(2 * sizeof(int));
        memcpy(CMSG_DATA(c), &file, sizeof(file));
        memcpy(CMSG_DATA(c) + sizeof(file), &file, sizeof(file));
        CHECK(sendmsg(pair[0], &message, MSG_NOSIGNAL) == 1);
        struct gb_rights_receiver received;
        char byte;
        gb_rights_prepare(&received, &byte, 1, true);
        gb_ticket ticket;
        CHECK(gb_reactor_message(r, 1, receiver, GB_IO_RECVMSG, &received.message, 0, nullptr,
                                 &ticket) == 0);
        struct gb_io_event event = msg_one(r);
        CHECK(event.ticket == ticket && event.result == 1);
        CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);
        CHECK(gb_rights_collect(&received, event.result, &unexpected) == -EMSGSIZE &&
              unexpected == -1);
        for (unsigned i = 1; i < filled; ++i)
            CHECK(close(fillers[i]) == 0);
        CHECK(gb_reactor_retire(r, 1, ticket) == 0 && wc_descriptors() == before);
    }
    struct gb_rights_receiver receive;
    char byte;
    gb_rights_prepare(&receive, &byte, 1, true);
    gb_ticket pending, cancel;
    CHECK(gb_reactor_message(r, 1, receiver, GB_IO_RECVMSG, &receive.message, 0, nullptr,
                             &pending) == 0 &&
          gb_reactor_flush(r) >= 0);
    CHECK(gb_reactor_cancel(r, 1, pending, nullptr, &cancel) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_io_event e = msg_one(r);
        CHECK(e.ticket == pending || e.ticket == cancel);
        if (e.ticket == pending) {
            CHECK(e.result == -ECANCELED);
            int fd;
            CHECK(gb_rights_collect(&receive, e.result, &fd) == 0 && fd == -1);
        }
        CHECK(gb_reactor_retire(r, 1, e.ticket) == 0);
    }
    CHECK(wc_descriptors() == before && close(file) == 0);
    CHECK(gb_reactor_source_release(r, 1, sender) == 0 &&
          gb_reactor_source_release(r, 1, receiver) == 0 && gb_reactor_destroy(&r) == 0);
}

static void run_message(void)
{
    unsigned before = wc_descriptors();
    msg_messages(false);
    CHECK(wc_descriptors() == before);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        msg_messages(true);
        _Exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ==========================================================================
 * 8. worker_input_cursor_test
 * ========================================================================== */

static void wic_scenario(uint32_t count, bool framing)
{
    uint8_t header[GB_WORKER_HEADER_BYTES];
    uint8_t *data = malloc(200000);
    uint8_t *oracle = malloc(2 * 1024 * 1024);
    CHECK(data && oracle);
    for (size_t i = 0; i < sizeof(header); ++i)
        header[i] = (uint8_t)(i + 177);
    for (uint32_t i = 0; i < 200000; ++i)
        data[i] = (uint8_t)(i * 17 + i / 512);
    struct gb_worker worker = {.owner = gb_worker__owner_cookie(),
                               .outgoing_fd = -1,
                               .epoch = 7,
                               .phase = IDLE,
                               .image = GB_WORKER_SOURCE,
                               .reactor = (void *)data,
                               .socket_source = 9,
                               .transmit = header,
                               .transmit_capacity = sizeof(header),
                               .transmit_length = sizeof(header),
                               .transmitted = sizeof(header),
                               .limits = {.max_input_bytes = 2 * 1024 * 1024}};
    struct gb_worker_input *input = nullptr;
    uint64_t sequence;
    CHECK(gb_worker_input_prepare(&input, &worker, count, test_deadline(), &sequence) == 0);
    uint32_t first_length = count ? count == 1 ? 131073 : 1 : 0;
    uint8_t *frame = nullptr;
    if (framing) {
        frame = malloc(GB_WORKER_HEADER_BYTES + first_length);
        CHECK(frame && gb_worker_input_frame(input, frame, 31) == -EINVAL &&
              gb_worker_input_frame(input, &worker, sizeof(worker)) == -EINVAL &&
              gb_worker_input_frame(input, input, sizeof(*input)) == -EINVAL &&
              gb_worker_input_frame(input, frame, GB_WORKER_HEADER_BYTES + first_length) == 0 &&
              gb_worker_input_append(input, frame, 1) == -EINVAL &&
              gb_worker_input_append(input, data, 1) == -EINVAL);
        memcpy(frame, header, sizeof(header));
        if (first_length)
            memcpy(frame + GB_WORKER_HEADER_BYTES, data, first_length);
    }
    CHECK(gb_worker_input_append(input, input, 1) == -EINVAL);
    if (count)
        CHECK(gb_worker_input_append(input, input->spans, 1) == -EINVAL);
    if (count > 2)
        CHECK(gb_worker_input_append(input, input->spans + input->capacity, 1) == -EINVAL);
    wic_expected_length = sizeof(header);
    memcpy(oracle, header, sizeof(header));
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t length = i == count / 2 ? 131073 : 1 + i % 33;
        uint32_t offset = (i * 271) % (200000 - length);
        CHECK(gb_worker_input_append(input,
                                     framing && !i ? frame + GB_WORKER_HEADER_BYTES : data + offset,
                                     length) == 0);
        memcpy(oracle + wic_expected_length, data + offset, length);
        wic_expected_length += length;
    }
    input->phase = INPUT_BUSY;
    worker.input = input;
    worker.input_index = 0;
    worker.input_start = framing ? 0 : GB_WORKER_HEADER_BYTES;
    worker.transmit_length = wic_expected_length;
    worker.transmitted = 0;
    worker.phase = BUSY;
    wic_expected_stream = oracle;
    wic_acknowledged = 0;
    wic_messages = 0;
    wic_expected_right = -1;
    const uint32_t partial[] = {1, 3, 31, 32, 33, 257, 4096, 65535, 65536};
    unsigned step = 0;
    while (wic_acknowledged < wic_expected_length) {
        CHECK(gb_worker__arm_transmit(&worker) == 0 && worker.operations[TRANSMIT].ticket);
        unsigned count_before = wic_messages;
        struct iovec before[1024];
        size_t vectors = wic_last_message ? wic_last_message->msg_iovlen : 0;
        if (vectors)
            memcpy(before, wic_last_message->msg_iov, vectors * sizeof(*before));
        CHECK(gb_worker__arm_transmit(&worker) == 0 && wic_messages == count_before);
        if (vectors)
            CHECK(wic_last_message->msg_iovlen == vectors &&
                  !memcmp(before, wic_last_message->msg_iov, vectors * sizeof(*before)));
        CHECK(gb_worker_input_discard(input) == -EBUSY &&
              gb_worker_input_destroy(&input) == -EBUSY);
        size_t n = partial[step++ % (sizeof(partial) / sizeof(partial[0]))];
        if (n > wic_offered)
            n = wic_offered;
        wic_acknowledged += n;
        worker.transmitted += n;
        worker.operations[TRANSMIT].ticket = 0;
    }
    CHECK(gb_worker__arm_transmit(&worker) == 0 && !worker.operations[TRANSMIT].ticket);
    gb_worker__end_input_borrow(&worker);
    CHECK(!gb_worker_input_pending(input) && gb_worker_input_destroy(&input) == 0);
    free(oracle);
    free(data);
    free(frame);
}

static void wic_resource_cursor(void)
{
    size_t size = 131079;
    uint8_t *bytes = malloc(size);
    CHECK(bytes);
    for (size_t i = 0; i < size; ++i)
        bytes[i] = (uint8_t)(i * 19);
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    struct gb_worker worker = {.owner = gb_worker__owner_cookie(),
                               .epoch = 7,
                               .image = GB_WORKER_RENDERER,
                               .reactor = (void *)bytes,
                               .socket_source = 9,
                               .transmit = bytes,
                               .transmit_capacity = size,
                               .transmit_length = size,
                               .outgoing_fd = fd};
    wic_expected_stream = bytes;
    wic_expected_length = size;
    wic_acknowledged = 0;
    wic_expected_right = fd;
    CHECK(gb_worker__arm_transmit(&worker) == 0 && wic_last_message == &worker.send_message);
    unsigned previous = wic_messages;
    CHECK(gb_worker__arm_transmit(&worker) == 0 && wic_messages == previous &&
          fcntl(fd, F_GETFD) >= 0);
    worker.transmitted = wic_acknowledged = 1;
    worker.operations[TRANSMIT].ticket = 0;
    wic_expected_right = -1;
    while (wic_acknowledged < size) {
        CHECK(gb_worker__arm_transmit(&worker) == 0 && !wic_last_message);
        size_t n = wic_offered < 137 ? wic_offered : 137;
        wic_acknowledged += n;
        worker.transmitted = wic_acknowledged;
        worker.operations[TRANSMIT].ticket = 0;
    }
    uint64_t sequence = 999;
    for (unsigned role = GB_WORKER_SOURCE; role <= GB_WORKER_RESOLVER; ++role) {
        if (role == GB_WORKER_RENDERER || role == GB_WORKER_PREPARER)
            continue;
        worker.image = (enum gb_worker_image)role;
        CHECK(gb_worker_invoke_resource(&worker, nullptr, 0, fd, test_deadline(), &sequence) ==
                  -ENOTSUP &&
              sequence == 999 && fcntl(fd, F_GETFD) >= 0);
    }
    gb_worker__end_input_borrow(&worker);
    CHECK(worker.outgoing_fd == -1 && fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    free(bytes);
}

static unsigned wic_notifications;
static void wic_notified(void *context)
{
    struct gb_worker *worker = context;
    size_t bytes;
    CHECK(gb_worker_allocation(worker, &bytes) == -EBUSY);
    ++wic_notifications;
}

static void wic_output_transfer(void)
{
    wic_notifications = 0;
    uint8_t *bytes = malloc(128);
    CHECK(bytes);
    memset(bytes, 0x57, 128);
    struct gb_worker worker = {.owner = gb_worker__owner_cookie(),
                               .output = bytes,
                               .output_capacity = 128,
                               .output_announced = true,
                               .response = {.sequence = 17, .length = 99}};
    struct gb_worker_output output = {};
    CHECK(!gb_worker_observe(&worker, wic_notified, &worker) && wic_notifications == 1);
    CHECK(gb_worker_take_output(&worker, 16, &output) == -ESTALE && !output.bytes);
    CHECK(!gb_worker_take_output(&worker, 17, &output) && output.bytes == bytes &&
          output.length == 99 && output.capacity == 128 && !worker.output &&
          !worker.output_capacity);
    CHECK(gb_worker_take_output(&worker, 17, &output) == -ESTALE && output.bytes == bytes);
    CHECK(!gb_worker_observe(&worker, nullptr, nullptr));
    gb_worker_output_destroy(&output);
    CHECK(!output.bytes && !output.capacity);
}

static void run_worker_input_cursor(void)
{
    wic_active = true;
    const uint32_t counts[] = {0, 1, 2, 3, 17, 1023, 1024, 1025, 4097};
    for (unsigned i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i) {
        wic_scenario(counts[i], false);
        wic_scenario(counts[i], true);
    }
    wic_resource_cursor();
    wic_active = false;
    wic_output_transfer();
}

/* ==========================================================================
 * 9. runtime_test
 * ========================================================================== */

static const char *rt_fixture_directory;
static const struct gb_wasm_limits rt_defaults = {.stack_bytes = 65536,
                                                  .max_memory_pages = 2,
                                                  .max_input_bytes = 100000,
                                                  .max_output_bytes = 100004};

static int rt_load(const char *name, const struct gb_wasm_limits *limits,
                   struct gb_wasm_module **module, struct gb_wasm_error *error)
{
    char path[4096];
    CHECK(snprintf(path, sizeof(path), "%s/%s.wasm", rt_fixture_directory, name) <
          (int)sizeof(path));
    FILE *file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file);
    CHECK(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    uint8_t *data = malloc((size_t)size);
    CHECK(data && fread(data, 1, (size_t)size, file) == (size_t)size);
    CHECK(fclose(file) == 0);
    int result = gb_wasm_load(module, data, (size_t)size, limits, error);
    memset(data, 0, (size_t)size);
    free(data);
    return result;
}

static uint32_t rt_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void rt_rejected(const char *name, int result, enum gb_wasm_stage stage)
{
    struct gb_wasm_module *module = nullptr;
    struct gb_wasm_error error;
    CHECK(rt_load(name, &rt_defaults, &module, &error) == result);
    CHECK(!module && error.error == result && error.stage == stage && error.detail[0]);
}

static void *rt_wrong_owner(void *unused)
{
    (void)unused;
    CHECK(gb_wasm_start() == -EXDEV);
    CHECK(gb_wasm_stop() == -EXDEV);
    return nullptr;
}

static void run_runtime(const char *wasm_dir)
{
    rt_fixture_directory = wasm_dir;
    CHECK(gb_wasm_stop() == -EINVAL);
    CHECK(gb_wasm_start() == 0 && gb_wasm_start() == -EALREADY);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, rt_wrong_owner, nullptr) == 0);
    CHECK(pthread_join(thread, nullptr) == 0);
    rt_rejected("forbidden_import", -EPERM, GB_WASM_LOAD);
    rt_rejected("oversized_memory", -EFBIG, GB_WASM_LOAD);
    rt_rejected("wrong_abi", -EPROTO, GB_WASM_VERSION);
    rt_rejected("old_abi", -EPROTO, GB_WASM_VERSION);
    rt_rejected("wrong_signature", -EPROTO, GB_WASM_EXPORTS);
    rt_rejected("clock", -EPERM, GB_WASM_LOAD);
    rt_rejected("calendar", -EPERM, GB_WASM_LOAD);
    rt_rejected("calendar_signature", -EPROTO, GB_WASM_LOAD);
    struct gb_wasm_module *a, *b;
    struct gb_wasm_error error;
    CHECK(rt_load("boundary", &rt_defaults, &a, &error) == 0);
    CHECK(rt_load("boundary", &rt_defaults, &b, &error) == 0);
    CHECK(gb_wasm_stop() == -EBUSY);
    const uint8_t *output;
    uint32_t size;
    CHECK(gb_wasm_initial_output(a, &output, &size) == 0 && size == 0);
    uint8_t command = 6;
    CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == 0);
    CHECK(size == 8 && rt_le32(output) == 4 && rt_le32(output + 4) == 1);
    CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == 0);
    CHECK(rt_le32(output + 4) == 2);
    CHECK(gb_wasm_invoke(b, &command, 1, &output, &size, &error) == 0);
    CHECK(rt_le32(output + 4) == 1);
    CHECK(gb_wasm_unload(&b) == 0 && !b && gb_wasm_unload(&b) == 0);
    for (command = 1; command <= 4; ++command) {
        int expected = command == 2 ? -EMSGSIZE : command == 4 ? -ECANCELED : -EFAULT;
        CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == expected);
        CHECK(output == nullptr && size == 0 && error.error == expected);
        CHECK(gb_wasm_initial_output(a, &output, &size) == 0 && size == 0);
        if (command == 4)
            CHECK(error.guest_status == 42);
        uint8_t echo[] = {0, 2, 3, 4};
        CHECK(gb_wasm_invoke(a, echo, sizeof(echo), &output, &size, &error) == 0);
        CHECK(size == 8 && rt_le32(output) == 4 && !memcmp(output + 4, echo, 4));
    }
    command = 5;
    CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == 0);
    CHECK(size == 8 && rt_le32(output + 4) == UINT32_MAX);
    uint8_t *large = malloc(100001);
    CHECK(large);
    for (uint32_t i = 0; i < 100001; ++i)
        large[i] = (uint8_t)i;
    CHECK(gb_wasm_invoke(a, large, 100000, &output, &size, &error) == 0);
    CHECK(size == 100004 && rt_le32(output) == 100000 && !memcmp(output + 4, large, 100000));
    CHECK(gb_wasm_invoke(a, large, 100001, &output, &size, &error) == -EMSGSIZE);
    CHECK(size == 0 && !output);
    free(large);
    command = 7;
    CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == 0);
    CHECK(size == 9 && rt_le32(output) == 1 && output[4] == 7 && rt_le32(output + 5) == 0);
    CHECK(gb_wasm_unload(&a) == 0);
    struct gb_wasm_limits limits = rt_defaults;
    limits.max_output_bytes = 4;
    CHECK(rt_load("boundary", &limits, &a, &error) == 0);
    CHECK(gb_wasm_invoke(a, &command, 1, &output, &size, &error) == -EMSGSIZE);
    CHECK(size == 0 && !output);
    CHECK(gb_wasm_invoke(a, nullptr, 0, &output, &size, &error) == 0);
    CHECK(size == 4 && rt_le32(output) == 0);
    CHECK(gb_wasm_unload(&a) == 0);
    CHECK(rt_load("start", &rt_defaults, &a, &error) == 0);
    CHECK(gb_wasm_initial_output(a, &output, &size) == 0);
    CHECK(size == 11 && rt_le32(output) == 7 && !memcmp(output + 4, "startup", 7));
    CHECK(gb_wasm_unload(&a) == 0);
    CHECK(rt_load("start", &limits, &a, &error) == -EMSGSIZE && !a);
    CHECK(error.stage == GB_WASM_INSTANTIATE);
    limits = rt_defaults;
    limits.capabilities = GB_WASM_CAP_MONOTONIC;
    CHECK(rt_load("clock", &limits, &a, &error) == 0);
    uint64_t before = test_now();
    CHECK(gb_wasm_invoke(a, nullptr, 0, &output, &size, &error) == 0);
    uint64_t stamp = (uint64_t)rt_le32(output + 4) | (uint64_t)rt_le32(output + 8) << 32;
    CHECK(size == 12 && rt_le32(output) == 8 && stamp >= before && stamp <= test_now());
    CHECK(gb_wasm_unload(&a) == 0);
    CHECK(rt_load("entropy", &rt_defaults, &a, &error) == -EPERM && !a);
    struct gb_wasm_limits random_limits = rt_defaults;
    random_limits.capabilities = GB_WASM_CAP_ENTROPY;
    CHECK(!rt_load("entropy", &random_limits, &a, &error) &&
          !gb_wasm_invoke(a, nullptr, 0, &output, &size, &error) && size == 36 &&
          rt_le32(output) == 32);
    uint8_t first_seed[32];
    memcpy(first_seed, output + 4, 32);
    CHECK(!gb_wasm_invoke(a, nullptr, 0, &output, &size, &error) && size == 36 &&
          memcmp(first_seed, output + 4, 32) && !gb_wasm_unload(&a));
    CHECK(rt_load("bad_reserve", &rt_defaults, &a, &error) == 0);
    uint8_t bytes[2] = {};
    CHECK(gb_wasm_invoke(a, bytes, sizeof(bytes), &output, &size, &error) == -EFAULT);
    CHECK(error.stage == GB_WASM_RESERVE && size == 0 && !output);
    CHECK(gb_wasm_unload(&a) == 0);
    CHECK(gb_wasm_stop() == 0 && gb_wasm_stop() == -EINVAL);
    CHECK(gb_wasm_start() == 0 && gb_wasm_stop() == 0);
}

/* ==========================================================================
 * 10. supervisor_test (normal + --closed-stdio in forked child)
 * ========================================================================== */

struct sup_observed {
    struct gb_worker *worker;
    unsigned ready, results, failures, closed;
    int status, failure_status, closed_status;
    uint32_t length, records;
    uint64_t sequence;
    uint8_t bytes[100004];
    const uint8_t *response_view;
    struct gb_wasm_error diagnostic;
};

static struct gb_reactor *sup_reactor;
static struct sup_observed sup_obs[2];
static const char *sup_worker_program, *sup_peer_program, *sup_fixture_directory;
static uint64_t sup_epoch = 1;
static const struct gb_wasm_limits sup_limits = {.stack_bytes = 65536,
                                                 .max_memory_pages = 2,
                                                 .max_input_bytes = 100000,
                                                 .max_output_bytes = 100004};

static void sup_collect(struct sup_observed *seen)
{
    struct gb_worker_notice notice;
    int result;
    while ((result = gb_worker_next(seen->worker, &notice)) > 0) {
        if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            CHECK(notice.usage.available && notice.usage.peak_rss_kib);
            ++seen->closed;
            seen->closed_status = notice.status;
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            ++seen->failures;
            seen->failure_status = notice.status;
        } else {
            if (notice.kind == GB_WORKER_NOTICE_READY)
                ++seen->ready;
            else
                ++seen->results;
            seen->status = notice.status;
            seen->length = notice.length;
            seen->records = notice.records;
            seen->sequence = notice.sequence;
            seen->diagnostic = notice.diagnostic;
            seen->response_view = notice.bytes;
            CHECK(notice.length <= sizeof(seen->bytes));
            if (notice.length)
                memcpy(seen->bytes, notice.bytes, notice.length);
        }
    }
    CHECK(result == 0);
}

static void sup_turn(void)
{
    for (unsigned i = 0; i < 2; ++i)
        if (sup_obs[i].worker)
            CHECK(gb_worker_progress(sup_obs[i].worker) == 0);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(sup_reactor, events, 32, test_deadline(), &count) == 0 && count > 0);
    for (size_t i = 0; i < count; ++i) {
        struct gb_worker *worker = events[i].context;
        struct gb_io_event wrong = events[i];
        ++wrong.owner;
        CHECK(gb_worker_accept(worker, &wrong) == -EPROTO);
        int accepted = gb_worker_accept(worker, &events[i]);
        CHECK(accepted == 0);
        CHECK(gb_worker_accept(worker, &events[i]) == -ESTALE);
    }
    for (unsigned i = 0; i < 2; ++i)
        if (sup_obs[i].worker)
            sup_collect(&sup_obs[i]);
}

static void sup_await_count(const unsigned *value, unsigned expected)
{
    uint64_t end = test_deadline();
    while (*value < expected) {
        CHECK(test_now() < end);
        sup_turn();
    }
    CHECK(*value == expected);
}

static void sup_start(unsigned index, const char *name, uint64_t timeout_ns)
{
    CHECK(!sup_obs[index].worker);
    sup_obs[index] = (struct sup_observed){};
    char path[4096];
    CHECK(snprintf(path, sizeof(path), "%s/%s.wasm", sup_fixture_directory, name) <
          (int)sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(gb_worker_start(&sup_obs[index].worker, sup_reactor, sup_epoch++, sup_worker_program, fd,
                          &sup_limits, test_now() + timeout_ns) == 0);
    CHECK(close(fd) == 0);
    CHECK(gb_worker_destroy(&sup_obs[index].worker) == -EBUSY);
}

static void sup_finish(unsigned index, bool graceful, int expected)
{
    struct sup_observed *seen = &sup_obs[index];
    if (!seen->closed) {
        CHECK((graceful ? gb_worker_shutdown(seen->worker, test_deadline())
                        : gb_worker_abort(seen->worker, 0)) == 0);
        sup_await_count(&seen->closed, 1);
    }
    CHECK(seen->closed_status == expected);
    CHECK(gb_worker_destroy(&seen->worker) == 0 && !seen->worker);
}

static void sup_invoke(unsigned index, const void *bytes, uint32_t length, uint64_t budget)
{
    uint64_t sequence;
    CHECK(gb_worker_invoke(sup_obs[index].worker, bytes, length, test_now() + budget, &sequence) ==
          0);
    CHECK(sequence == (uint64_t)sup_obs[index].results + 1);
    CHECK(gb_worker_invoke(sup_obs[index].worker, bytes, length, test_deadline(), &sequence) ==
          -EBUSY);
}

static void sup_peer_cases(void)
{
    for (uint8_t mode = 1; mode <= 7; ++mode) {
        char path[] = "/tmp/gaybar-peer-XXXXXX";
        int fd = mkstemp(path);
        CHECK(fd >= 0 && write(fd, &mode, 1) == 1 && close(fd) == 0);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        CHECK(fd >= 0 && unlink(path) == 0);
        sup_obs[0] = (struct sup_observed){};
        CHECK(gb_worker_start(&sup_obs[0].worker, sup_reactor, sup_epoch++, sup_peer_program, fd,
                              &sup_limits, test_deadline()) == 0);
        CHECK(close(fd) == 0);
        if (mode == 6) {
            sup_await_count(&sup_obs[0].ready, 1);
            uint8_t input[] = {0, 10, 20};
            sup_invoke(0, input, sizeof(input), 5'000'000'000);
            sup_await_count(&sup_obs[0].results, 1);
            CHECK(!sup_obs[0].status && sup_obs[0].records == 1 && sup_obs[0].length == 7);
            CHECK(!memcmp(sup_obs[0].bytes + 4, input, sizeof(input)));
            sup_finish(0, true, 0);
        } else {
            sup_await_count(&sup_obs[0].closed, 1);
            CHECK(sup_obs[0].failures == 1);
            CHECK(sup_obs[0].ready == (mode == 1 ? 1u : 0u));
            int error = mode == 1 ? -ECONNRESET : -EPROTO;
            CHECK(sup_obs[0].failure_status == error);
            sup_finish(0, false, error);
        }
    }
}

static void sup_run_body(const char *worker_bin, const char *peer_bin, const char *wasm_dir,
                         bool closed_stdio)
{
    if (closed_stdio)
        CHECK(close(0) == 0 && close(1) == 0 && close(2) == 0);
    sup_worker_program = worker_bin;
    sup_peer_program = peer_bin;
    sup_fixture_directory = wasm_dir;
    sup_epoch = 1;
    memset(sup_obs, 0, sizeof(sup_obs));
    unsigned descriptors = wc_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&sup_reactor, &config, &diagnostic) == 0);
    sup_start(0, "boundary", 5'000'000'000);
    sup_start(1, "spin", 5'000'000'000);
    sup_await_count(&sup_obs[0].ready, 1);
    sup_await_count(&sup_obs[1].ready, 1);
    CHECK(!sup_obs[0].status && !sup_obs[1].status);
    uint8_t spin = 0;
    sup_invoke(1, &spin, 1, 30'000'000);
    uint8_t *input = malloc(100000);
    CHECK(input);
    for (uint32_t i = 0; i < 100000; ++i)
        input[i] = (uint8_t)i;
    for (unsigned i = 0; i < 12; ++i) {
        sup_invoke(0, input, 100000, 5'000'000'000);
        sup_await_count(&sup_obs[0].results, i + 1);
        CHECK(sup_obs[0].status == 0 && sup_obs[0].records == 1 && sup_obs[0].length == 100004);
        CHECK(gb_get_u32(sup_obs[0].bytes) == 100000 &&
              !memcmp(sup_obs[0].bytes + 4, input, 100000));
    }
    const uint32_t splits[] = {0, 1, 65503, 65504, 65505, 99999, 100000};
    for (unsigned i = 0; i < sizeof(splits) / sizeof(splits[0]); ++i) {
        unsigned wanted = sup_obs[0].results + 1;
        uint64_t sequence;
        CHECK(gb_worker_invoke_borrowed(sup_obs[0].worker, sup_obs[0].response_view, 1, nullptr, 0,
                                        test_deadline(), &sequence) == -EINVAL);
        CHECK(gb_worker_invoke_borrowed(sup_obs[0].worker, input, splits[i], input + splits[i],
                                        100000 - splits[i], test_deadline(), &sequence) == 0);
        sup_await_count(&sup_obs[0].results, wanted);
        CHECK(!sup_obs[0].status && sup_obs[0].length == 100004 &&
              !memcmp(sup_obs[0].bytes + 4, input, 100000));
    }
    free(input);
    sup_await_count(&sup_obs[1].closed, 1);
    CHECK(sup_obs[1].failures == 1 && sup_obs[1].failure_status == -ETIMEDOUT &&
          !sup_obs[1].results);
    sup_finish(1, false, -ETIMEDOUT);
    sup_finish(0, true, 0);
    sup_start(0, "start_spin", 30'000'000);
    sup_await_count(&sup_obs[0].closed, 1);
    CHECK(!sup_obs[0].ready && sup_obs[0].failure_status == -ETIMEDOUT);
    sup_finish(0, false, -ETIMEDOUT);
    sup_start(0, "boundary", 5'000'000'000);
    sup_await_count(&sup_obs[0].ready, 1);
    uint8_t trap = 3;
    sup_invoke(0, &trap, 1, 5'000'000'000);
    sup_await_count(&sup_obs[0].closed, 1);
    CHECK(sup_obs[0].results == 1 && sup_obs[0].status == -EFAULT && !sup_obs[0].length);
    CHECK(sup_obs[0].diagnostic.stage == GB_WASM_INVOKE && sup_obs[0].diagnostic.detail[0]);
    sup_finish(0, false, -EFAULT);
    sup_start(0, "wrong_abi", 5'000'000'000);
    sup_await_count(&sup_obs[0].closed, 1);
    CHECK(sup_obs[0].ready == 1 && sup_obs[0].status == -EPROTO && !sup_obs[0].length);
    sup_finish(0, false, -EPROTO);
    sup_start(0, "boundary", 5'000'000'000);
    CHECK(gb_worker_abort(sup_obs[0].worker, 0) == 0);
    sup_await_count(&sup_obs[0].closed, 1);
    sup_finish(0, false, 0);
    sup_peer_cases();
    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(sup_reactor, &stats) == 0 && !stats.operations && !stats.sources);
    CHECK(gb_reactor_destroy(&sup_reactor) == 0);
    CHECK(wc_descriptors() == descriptors);
}

static void run_supervisor(const char *worker_bin, const char *peer_bin, const char *wasm_dir)
{
    sup_run_body(worker_bin, peer_bin, wasm_dir, false);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        sup_run_body(worker_bin, peer_bin, wasm_dir, true);
        _Exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ==========================================================================
 * 11. supervisor_group_test
 * ========================================================================== */

struct sg_member_obs {
    struct gb_worker *worker;
    unsigned ready, results, failures, closed;
    int status, failure_status, closed_status;
    uint32_t length, records;
    uint8_t bytes[1024];
};

static struct gb_reactor *sg_reactor;
static struct gb_worker_group *sg_group;
static struct sg_member_obs sg_members[3];

static uint64_t sg_deadline(void)
{
    return test_now() + UINT64_C(30'000'000'000);
}

static pid_t sg_pid_from_pidfd(int pidfd)
{
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pidfd);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    CHECK(close(fd) == 0 && n > 0);
    buf[n] = '\0';
    const char *p = strstr(buf, "Pid:\t");
    CHECK(p != nullptr);
    long pid = strtol(p + 5, nullptr, 10);
    CHECK(pid > 0);
    return (pid_t)pid;
}

static bool sg_collect_member(struct sg_member_obs *m)
{
    if (!m->worker)
        return false;
    struct gb_worker_notice notice;
    bool any = false;
    int r;
    while ((r = gb_worker_next(m->worker, &notice)) > 0) {
        any = true;
        if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            ++m->closed;
            m->closed_status = notice.status;
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            ++m->failures;
            m->failure_status = notice.status;
        } else {
            if (notice.kind == GB_WORKER_NOTICE_READY)
                ++m->ready;
            else
                ++m->results;
            m->status = notice.status;
            m->length = notice.length;
            m->records = notice.records;
            CHECK(notice.length <= sizeof(m->bytes));
            if (notice.length)
                memcpy(m->bytes, notice.bytes, notice.length);
        }
    }
    CHECK(r == 0);
    return any;
}

static void sg_pump(uint64_t end)
{
    if (sg_group)
        CHECK(gb_worker_group_progress(sg_group) == 0);
    bool any = false;
    for (unsigned i = 0; i < 3; ++i) {
        if (sg_members[i].worker)
            CHECK(gb_worker_progress(sg_members[i].worker) == 0);
        if (sg_collect_member(&sg_members[i]))
            any = true;
    }
    if (any)
        return;
    struct gb_io_event events[32];
    size_t count = 0;
    CHECK(gb_reactor_poll(sg_reactor, events, 32, end, &count) == 0);
    for (size_t i = 0; i < count; ++i) {
        struct gb_worker *w = events[i].context;
        CHECK(gb_worker_accept(w, &events[i]) == 0);
    }
    if (sg_group)
        CHECK(gb_worker_group_progress(sg_group) == 0);
    for (unsigned i = 0; i < 3; ++i)
        (void)sg_collect_member(&sg_members[i]);
}

static int sg_compile_aot(const char *compiler_bin, const char *wasm_path, int cache_fd,
                          const struct gb_wasm_limits *limits, uint64_t *epoch)
{
    int src_fd = open(wasm_path, O_RDONLY | O_CLOEXEC);
    CHECK(src_fd >= 0);
    int out_fd = memfd_create("group-aot", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(out_fd >= 0);
    struct gb_worker *comp = nullptr;
    uint64_t dl = sg_deadline();
    CHECK(gb_worker_start_compiler(&comp, sg_reactor, (*epoch)++, compiler_bin, src_fd, out_fd,
                                   cache_fd, limits, dl, false) == 0);
    CHECK(close(src_fd) == 0);
    bool ready = false, closed = false;
    while (!closed) {
        CHECK(test_now() < dl);
        CHECK(gb_worker_progress(comp) == 0);
        struct gb_worker_notice notice;
        int r;
        while ((r = gb_worker_next(comp, &notice)) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_READY) {
                CHECK(notice.status == 0);
                ready = true;
                int sr = gb_worker_shutdown(comp, dl);
                CHECK(sr == 0 || sr == -ESHUTDOWN || sr == -EALREADY);
            } else if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                CHECK(notice.status == 0);
                closed = true;
            } else {
                CHECK(false);
            }
        }
        CHECK(r == 0);
        if (closed)
            break;
        struct gb_io_event ev[8];
        size_t n = 0;
        CHECK(gb_reactor_poll(sg_reactor, ev, 8, dl, &n) == 0);
        for (size_t i = 0; i < n; ++i)
            CHECK(gb_worker_accept(ev[i].context, &ev[i]) == 0);
    }
    CHECK(ready && gb_worker_destroy(&comp) == 0);
    return out_fd;
}

static void run_supervisor_group(const char *worker_bin, const char *compiler_bin,
                                 const char *wasm_dir)
{
    unsigned fds_before = wc_descriptors();
    char wasm_path[4096];
    CHECK(snprintf(wasm_path, sizeof(wasm_path), "%s/boundary.wasm", wasm_dir) <
          (int)sizeof(wasm_path));

    char cache_dir[] = "/tmp/gaybar-sup-group-XXXXXX";
    CHECK(mkdtemp(cache_dir) != nullptr);
    int cache_fd = open(cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache_fd >= 0);
    gb_test_seed_cache(cache_fd);

    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&sg_reactor, &cfg, &diag) == 0);

    struct gb_wasm_limits lim = {.stack_bytes = 65536,
                                 .max_memory_pages = 4,
                                 .max_input_bytes = 4096,
                                 .max_output_bytes = 4096};
    uint64_t next_epoch = 1, group_epoch = 100;
    int art_fd = sg_compile_aot(compiler_bin, wasm_path, cache_fd, &lim, &next_epoch);

    memset(sg_members, 0, sizeof(sg_members));
    CHECK(gb_worker_group_create(&sg_group, sg_reactor, group_epoch++, worker_bin, 8192, 8192,
                                 sg_deadline()) == 0);
    uint32_t member_count = 0;
    bool grp_ready = false, grp_closed = false;
    int grp_error = 0;
    uint64_t dl = sg_deadline();
    while (!grp_ready) {
        CHECK(test_now() < dl);
        sg_pump(dl);
        CHECK(gb_worker_group_status(sg_group, &member_count, &grp_ready, &grp_closed,
                                     &grp_error) == 0);
        CHECK(!grp_closed && !grp_error);
    }

    int pfd = -1;
    CHECK(gb_worker_group_pidfd(sg_group, &pfd) == 0 && pfd >= 0);
    pid_t shared_pid = sg_pid_from_pidfd(pfd);
    CHECK(shared_pid > 1);

    dl = sg_deadline();
    for (unsigned i = 0; i < 3; ++i) {
        sg_members[i] = (struct sg_member_obs){};
        CHECK(gb_worker_start_grouped(&sg_members[i].worker, sg_group, next_epoch++, art_fd, &lim,
                                      sg_deadline()) == 0);
    }
    while (sg_members[0].ready < 1 || sg_members[1].ready < 1 || sg_members[2].ready < 1) {
        CHECK(test_now() < dl);
        sg_pump(dl);
    }
    CHECK(gb_worker_group_status(sg_group, &member_count, &grp_ready, &grp_closed, &grp_error) ==
          0);
    CHECK(member_count == 3 && grp_ready && !grp_closed && !grp_error);

    int pfd_after = -1;
    CHECK(gb_worker_group_pidfd(sg_group, &pfd_after) == 0 &&
          sg_pid_from_pidfd(pfd_after) == shared_pid);

    uint8_t cmd_inc = 6;
    uint64_t seq = 0;
    dl = sg_deadline();
    CHECK(gb_worker_invoke(sg_members[0].worker, &cmd_inc, 1, sg_deadline(), &seq) == 0);
    CHECK(gb_worker_invoke(sg_members[0].worker, &cmd_inc, 1, sg_deadline(), &seq) == -EBUSY);
    CHECK(gb_worker_invoke(sg_members[1].worker, &cmd_inc, 1, sg_deadline(), &seq) == 0);
    while (sg_members[0].results < 1 || sg_members[1].results < 1) {
        CHECK(test_now() < dl);
        sg_pump(dl);
    }
    CHECK(gb_get_u32(sg_members[0].bytes + 4) == 1);
    CHECK(gb_get_u32(sg_members[1].bytes + 4) == 1);

    dl = sg_deadline();
    CHECK(gb_worker_invoke(sg_members[0].worker, &cmd_inc, 1, sg_deadline(), &seq) == 0);
    CHECK(gb_worker_invoke(sg_members[2].worker, &cmd_inc, 1, sg_deadline(), &seq) == 0);
    while (sg_members[0].results < 2 || sg_members[2].results < 1) {
        CHECK(test_now() < dl);
        sg_pump(dl);
    }
    CHECK(gb_get_u32(sg_members[0].bytes + 4) == 2);
    CHECK(gb_get_u32(sg_members[2].bytes + 4) == 1);

    dl = sg_deadline();
    CHECK(gb_worker_shutdown(sg_members[1].worker, sg_deadline()) == 0);
    while (sg_members[1].closed < 1) {
        CHECK(test_now() < dl);
        sg_pump(dl);
    }
    CHECK(sg_members[1].closed_status == 0 && gb_worker_destroy(&sg_members[1].worker) == 0);
    CHECK(gb_worker_group_status(sg_group, &member_count, &grp_ready, &grp_closed, &grp_error) ==
          0);
    CHECK(member_count == 2 && !grp_closed);

    dl = sg_deadline();
    CHECK(gb_worker_invoke(sg_members[0].worker, &cmd_inc, 1, sg_deadline(), &seq) == 0);
    while (sg_members[0].results < 3) {
        CHECK(test_now() < dl);
        sg_pump(dl);
    }
    CHECK(gb_get_u32(sg_members[0].bytes + 4) == 3);

    uint8_t cmd_trap = 3;
    dl = sg_deadline();
    CHECK(gb_worker_invoke(sg_members[2].worker, &cmd_trap, 1, sg_deadline(), &seq) == 0);
    while (sg_members[0].closed < 1 || sg_members[2].closed < 1 || !grp_closed) {
        CHECK(test_now() < dl);
        sg_pump(dl);
        CHECK(gb_worker_group_status(sg_group, &member_count, &grp_ready, &grp_closed,
                                     &grp_error) == 0);
    }
    CHECK(sg_members[2].status == -EFAULT || sg_members[2].failure_status == -EFAULT);
    CHECK(gb_worker_destroy(&sg_members[0].worker) == 0);
    CHECK(gb_worker_destroy(&sg_members[2].worker) == 0);
    CHECK(gb_worker_group_destroy(&sg_group) == 0 && !sg_group);

    CHECK(close(art_fd) == 0);
    gb_test_wipe_dir(cache_fd);
    CHECK(close(cache_fd) == 0 && rmdir(cache_dir) == 0);

    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(sg_reactor, &stats) == 0 && !stats.operations && !stats.sources);
    CHECK(gb_reactor_destroy(&sg_reactor) == 0);
    CHECK(wc_descriptors() == fds_before);
}

/* ==========================================================================
 * 12. supervisor_fault_test
 * ========================================================================== */

static void run_supervisor_fault(const char *worker_bin, const char *wasm_dir,
                                 const char *resource_peer)
{
    char path[4096];
    CHECK(snprintf(path, sizeof(path), "%s/boundary.wasm", wasm_dir) < (int)sizeof(path));
    unsigned descriptors = wc_descriptors();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    struct gb_reactor *r;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_wasm_limits limits = {.stack_bytes = 65536,
                                    .max_memory_pages = 2,
                                    .max_input_bytes = 100000,
                                    .max_output_bytes = 100004};
    uint8_t *input = calloc(1, 100000);
    CHECK(input);
    unsigned cases = 0;
    uint64_t epoch = 1;
    for (unsigned policy = 0; policy < 4; ++policy) {
        for (sf_fail_at = 1;; ++sf_fail_at) {
            sf_calls = 0;
            sf_fired = false;
            struct gb_worker *w;
            struct gb_worker_input *gather = nullptr;
            int result;
            if (policy == 2) {
                struct gb_preparer_limits native = {4096, 1, 64};
                sf_active = true;
                result = gb_worker_start_preparer(&w, r, epoch++, resource_peer, &native,
                                                  test_deadline());
                sf_active = false;
            } else {
                int fd = open(path, O_RDONLY | O_CLOEXEC);
                CHECK(fd >= 0);
                sf_active = true;
                result = gb_worker_start(&w, r, epoch++, worker_bin, fd, &limits, test_deadline());
                sf_active = false;
                CHECK(close(fd) == 0);
            }
            CHECK(result == 0 || result == -ENOMEM);
            bool ready = false, invoked = false, responded = false, stopped = false, closed = false,
                 failed = result < 0;
            uint64_t end = test_deadline();
            while (w && !closed) {
                CHECK(test_now() < end);
                sf_active = true;
                result = gb_worker_progress(w);
                sf_active = false;
                CHECK(result == 0 || result == -ENOMEM);
                struct gb_worker_notice notice;
                while ((result = gb_worker_next(w, &notice)) > 0) {
                    if (notice.kind == GB_WORKER_NOTICE_READY) {
                        CHECK(!notice.status);
                        ready = true;
                    }
                    if (notice.kind == GB_WORKER_NOTICE_RESULT) {
                        CHECK(!notice.status && notice.records == 1);
                        if (policy == 2)
                            CHECK(notice.has_resource && notice.length == 9 &&
                                  !memcmp(notice.bytes + 4, "lease", 5));
                        else
                            CHECK(!notice.has_resource && notice.length == 100004 &&
                                  !memcmp(notice.bytes + 4, input, 100000));
                        responded = true;
                    }
                    if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                        CHECK(notice.status == -ENOMEM);
                        failed = true;
                    }
                    if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                        CHECK(notice.status == 0 || notice.status == -ENOMEM);
                        closed = true;
                    }
                }
                CHECK(result == 0);
                if (closed)
                    break;
                if (ready && !invoked && !failed) {
                    uint64_t sequence;
                    sf_active = true;
                    if (policy == 3) {
                        result = gb_worker_input_prepare(&gather, w, 33, end, &sequence);
                        for (uint32_t i = 0; !result && i < 33; ++i) {
                            uint32_t begin = i * 100000 / 33, next = (i + 1) * 100000 / 33;
                            result = gb_worker_input_append(gather, input + begin, next - begin);
                        }
                        if (!result)
                            result = gb_worker_input_commit(gather);
                    } else
                        result = policy == 1
                                     ? gb_worker_invoke_borrowed(w, input, 60000, input + 60000,
                                                                 40000, end, &sequence)
                                     : gb_worker_invoke(w, input, policy == 2 ? 1 : 100000, end,
                                                        &sequence);
                    sf_active = false;
                    CHECK(result == 0 || result == -ENOMEM || result == -ESHUTDOWN);
                    if (result == -ENOMEM)
                        continue;
                    invoked = result == 0;
                }
                if (responded && !stopped && !failed) {
                    sf_active = true;
                    result = gb_worker_shutdown(w, end);
                    sf_active = false;
                    CHECK(result == 0 || result == -ENOMEM || result == -ESHUTDOWN);
                    if (result == -ENOMEM)
                        continue;
                    stopped = result == 0;
                }
                sf_active = true;
                result = gb_worker_progress(w);
                sf_active = false;
                CHECK(result == 0 || result == -ENOMEM);
                if (result < 0)
                    continue;
                struct gb_io_event events[32];
                size_t count;
                CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0 && count > 0);
                for (size_t i = 0; i < count; ++i) {
                    sf_active = true;
                    result = gb_worker_accept(w, &events[i]);
                    sf_active = false;
                    CHECK(result == 0 || result == -ENOMEM);
                }
            }
            if (w)
                CHECK(gb_worker_destroy(&w) == 0 && !w);
            CHECK(gb_worker_input_destroy(&gather) == 0);
            struct gb_reactor_stats stats;
            CHECK(gb_reactor_get_stats(r, &stats) == 0 && !stats.operations && !stats.sources);
            ++cases;
            if (!sf_fired)
                break;
        }
    }
    free(input);
    CHECK(gb_reactor_destroy(&r) == 0);
    CHECK(wc_descriptors() == descriptors && cases > 0);
}

/* ==========================================================================
 * 13. worker_resource_test & 14. worker_resource_fault_test
 * ========================================================================== */

static struct gb_worker_notice wr_next(struct gb_reactor *r, struct gb_worker *worker)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(worker) == 0);
        struct gb_worker_notice notice;
        int n = gb_worker_next(worker, &notice);
        CHECK(n >= 0);
        if (n)
            return notice;
        struct gb_io_event event;
        size_t count;
        CHECK(gb_reactor_poll(r, &event, 1, end, &count) == 0 && count &&
              gb_event_dispatch(&event) == 0);
    }
}

static int wr_resource(uint64_t bytes, uint8_t last)
{
    int fd = memfd_create("native-input", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)bytes) == 0 &&
          pwrite(fd, &last, 1, (off_t)(bytes - 1)) == 1 &&
          fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0);
    return fd;
}

static void wr_run(const char *peer, uint8_t mode)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    int arena = memfd_create("render-arena", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(arena >= 0 && ftruncate(arena, 4096) == 0 &&
          fcntl(arena, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    struct gb_renderer_limits limits = {1 << 20, 4 << 20, 24, 1 << 20, 1 << 24};
    struct gb_worker *worker;
    CHECK(gb_worker_start_renderer(&worker, r, 71, peer, arena, &limits, test_deadline()) == 0);
    CHECK(close(arena) == 0);
    struct gb_worker_notice notice = wr_next(r, worker);
    CHECK(notice.kind == GB_WORKER_NOTICE_READY && !notice.status);
    unsigned ready_fds = wc_descriptors();
    const uint64_t bytes = (uint64_t)UINT32_MAX + 4097;
    int fd = wr_resource(bytes, 'Z');
    uint32_t size = mode == 0 || mode == 2 ? 2 << 20 : 1;
    uint8_t *payload = malloc(size);
    CHECK(payload);
    for (uint32_t i = 0; i < size; ++i)
        payload[i] = (uint8_t)(i * 17);
    payload[0] = mode == 5 ? 3 : mode;
    uint64_t sequence = 999;
    CHECK(gb_worker_invoke_resource(worker, payload, size, -1, test_deadline(), &sequence) ==
              -EINVAL &&
          sequence == 999 && wc_descriptors() == ready_fds + 1);
    uint64_t deadline = mode == 2 || mode == 3 ? test_now() + 200'000'000 : test_deadline();
    CHECK(gb_worker_invoke_resource(worker, payload, size, fd, deadline, &sequence) == 0 &&
          sequence == 1);
    uint64_t ignored = 777;
    unsigned busy_fds = wc_descriptors();
    CHECK(gb_worker_invoke_resource(worker, nullptr, 0, fd, test_deadline(), &ignored) == -EBUSY &&
          ignored == 777 && wc_descriptors() == busy_fds);
    CHECK(close(fd) == 0 && wc_descriptors() == ready_fds + 1);
    memset(payload, 0, size);
    free(payload);
    if (mode == 5)
        CHECK(gb_worker_abort(worker, -ECANCELED) == 0);
    bool failed = false, closed = false, responded = false;
    unsigned stage = 0;
    uint64_t expected_size = bytes;
    uint32_t expected_last = 'Z';
    while (!closed) {
        notice = wr_next(r, worker);
        if (notice.kind == GB_WORKER_NOTICE_RESULT) {
            CHECK(mode == 0 && !failed && !notice.status && !notice.has_resource &&
                  notice.records == 1 && notice.length == 24 &&
                  gb_get_u64(notice.bytes + 4) == sequence &&
                  gb_get_u64(notice.bytes + 12) == expected_size &&
                  gb_get_u32(notice.bytes + 20) == expected_last);
            CHECK(wc_descriptors() == ready_fds);
            if (stage == 0 || stage == 2) {
                uint8_t ordinary = 1;
                CHECK(gb_worker_invoke(worker, &ordinary, 1, test_deadline(), &sequence) == 0 &&
                      sequence == (uint64_t)stage + 2);
                responded = true;
                ++stage;
            } else if (stage == 1) {
                expected_size = 17;
                expected_last = 'Y';
                int replacement = wr_resource(expected_size, (uint8_t)expected_last);
                uint8_t ordinary = 0;
                CHECK(gb_worker_invoke_resource(worker, &ordinary, 1, replacement, test_deadline(),
                                                &sequence) == 0 &&
                      sequence == 3 && close(replacement) == 0 &&
                      wc_descriptors() == ready_fds + 1);
                ++stage;
            } else
                CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED)
            failed = true;
        else {
            CHECK(notice.kind == GB_WORKER_NOTICE_CLOSED);
            closed = true;
        }
    }
    CHECK(mode == 0 ? responded && !failed : failed && !responded);
    CHECK(gb_worker_destroy(&worker) == 0 && gb_reactor_destroy(&r) == 0 &&
          wc_descriptors() == baseline);
}

static void wr_gpu_notices(const char *peer, uint8_t mode)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    struct gb_renderer_limits limits = {1 << 20, 4096, 4096, 1 << 20, 1 << 20};
    struct gb_worker *w = nullptr;
    if (mode == 23) {
        int arena = memfd_create("notice-role", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
        CHECK(arena >= 0 && !ftruncate(arena, 4096) &&
              !fcntl(arena, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) &&
              !gb_worker_start_renderer(&w, r, 71, peer, arena, &limits, test_deadline()) &&
              !close(arena));
    } else
        CHECK(!gb_worker_start_graphite(&w, r, 71, peer, &limits, 1 << 20, test_deadline()));
    struct gb_worker_notice event = wr_next(r, w);
    CHECK(event.kind == GB_WORKER_NOTICE_READY && !event.status);
    struct gb_worker_input *input = nullptr;
    uint64_t sequence, ignored;
    uint64_t deadline = mode == 21 ? test_now() + 200'000'000 : test_deadline();
    CHECK(!gb_worker_input_prepare(&input, w, 1, deadline, &sequence) &&
          !gb_worker_input_append(input, &mode, 1) && !gb_worker_input_commit(input));
    unsigned losses = 0;
    bool result = false, failed = false;
    for (;;) {
        event = wr_next(r, w);
        if (event.kind == GB_WORKER_NOTICE_GPU_LOSS) {
            CHECK((mode == 20 || mode == 21) && event.sequence == sequence &&
                  event.loss.epoch == 1 && event.loss.renderer == (losses ? 9u : 7u) &&
                  gb_worker_input_pending(input) == 1 &&
                  gb_worker_invoke(w, &mode, 1, test_deadline(), &ignored) == -EBUSY);
            ++losses;
        } else if (event.kind == GB_WORKER_NOTICE_RESULT) {
            CHECK(mode == 20 && losses == 2 && !result && !event.status && event.length == 5 &&
                  event.bytes[4] == 'R' && !gb_worker_input_pending(input));
            result = true;
            CHECK(!gb_worker_shutdown(w, test_deadline()));
        } else if (event.kind == GB_WORKER_NOTICE_FAILED) {
            CHECK(mode != 20 && !failed && event.status == (mode == 21 ? -ETIMEDOUT : -EPROTO));
            failed = true;
        } else {
            CHECK(event.kind == GB_WORKER_NOTICE_CLOSED && !gb_worker_input_pending(input));
            break;
        }
    }
    CHECK(losses == (mode == 20   ? 2u
                     : mode == 21 ? 1u
                                  : 0u) &&
          result == (mode == 20) && failed == (mode != 20) && !gb_worker_input_destroy(&input) &&
          !gb_worker_destroy(&w) && !gb_reactor_destroy(&r) && wc_descriptors() == baseline);
}

static void run_worker_resource(const char *render_peer)
{
    for (uint8_t mode = 0; mode <= 5; ++mode)
        if (mode != 1)
            wr_run(render_peer, mode);
    for (uint8_t mode = 20; mode <= 25; ++mode)
        wr_gpu_notices(render_peer, mode);
}

static void wrf_run(const char *peer, enum wrf_fault_kind scenario)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    int arena = memfd_create("fault-arena", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(arena >= 0 && ftruncate(arena, 4096) == 0 &&
          fcntl(arena, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    struct gb_renderer_limits limits = {1 << 20, 1 << 20, 24, 1 << 20, 1 << 24};
    struct gb_worker *worker;
    CHECK(gb_worker_start_renderer(&worker, r, 72, peer, arena, &limits, test_deadline()) == 0 &&
          close(arena) == 0);
    struct gb_worker_notice notice = wr_next(r, worker);
    CHECK(notice.kind == GB_WORKER_NOTICE_READY && !notice.status);
    int fd = memfd_create("fault-input", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, "Z", 1) == 1);
    uint32_t size = 200000;
    uint8_t *payload = malloc(size);
    CHECK(payload);
    for (uint32_t i = 0; i < size; ++i)
        payload[i] = (uint8_t)(i * 17);
    uint64_t sequence = 999;
    unsigned ready_fds = wc_descriptors();
    wrf_fault = scenario;
    wrf_fired = false;
    int result = gb_worker_invoke_resource(worker, payload, size, fd, test_deadline(), &sequence);
    CHECK(wrf_fired);
    wrf_fault = WRF_NONE;
    bool retry = scenario == WRF_ALLOCATION || scenario == WRF_DUPLICATION;
    if (retry) {
        CHECK(result == (scenario == WRF_ALLOCATION ? -ENOMEM : -EMFILE) && sequence == 999 &&
              wc_descriptors() == ready_fds && worker->outgoing_fd < 0 && worker->phase == IDLE);
        CHECK(gb_worker_invoke_resource(worker, payload, size, fd, test_deadline(), &sequence) ==
                  0 &&
              sequence == 1);
    } else {
        CHECK(result == (scenario == WRF_DEADLINE ? -ENOMEM : 0) &&
              sequence == (scenario == WRF_DEADLINE ? 999 : 1) && worker->outgoing_fd >= 0);
        CHECK(wc_descriptors() == ready_fds + 1);
    }
    CHECK(close(fd) == 0);
    free(payload);
    bool closed = false, failed = false, responded = false;
    while (!closed) {
        notice = wr_next(r, worker);
        if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            CHECK(!retry && worker->outgoing_fd >= 0);
            failed = true;
        } else if (notice.kind == GB_WORKER_NOTICE_RESULT) {
            CHECK(retry && !notice.status && worker->outgoing_fd < 0);
            responded = true;
            CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
        } else {
            CHECK(notice.kind == GB_WORKER_NOTICE_CLOSED && worker->outgoing_fd < 0);
            closed = true;
        }
    }
    CHECK(failed == !retry && responded == retry && gb_worker_destroy(&worker) == 0 &&
          gb_reactor_destroy(&r) == 0 && wc_descriptors() == baseline);
}

static void run_worker_resource_fault(const char *render_peer)
{
    for (enum wrf_fault_kind s = WRF_ALLOCATION; s <= WRF_SUBMISSION; ++s)
        wrf_run(render_peer, s);
}

/* ==========================================================================
 * 15. resource_worker_test & 16. worker_input_test
 * ========================================================================== */

static void rw_poll(struct gb_reactor *r, struct gb_worker *w, unsigned before,
                    bool *abort_on_rights)
{
    struct gb_io_event event;
    size_t count;
    CHECK(gb_reactor_poll(r, &event, 1, test_deadline(), &count) == 0 && count);
    if (abort_on_rights && !*abort_on_rights && wc_descriptors() > before) {
        *abort_on_rights = true;
        CHECK(gb_worker_abort(w, -ECANCELED) == 0);
    }
    CHECK(gb_event_dispatch(&event) == 0);
}

static void rw_run(const char *peer, uint8_t mode, bool abort_on_rights)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_worker *w;
    struct gb_preparer_limits limits = {4096, 32, 64};
    CHECK(gb_worker_start_preparer(&w, r, 1, peer, &limits, test_deadline()) == 0);
    bool ready = false, closed = false, responded = false, aborted = false, failed = false;
    uint64_t sequence = 0;
    int received = -1;
    unsigned active = wc_descriptors();
    uint64_t end = test_deadline();
    while (!closed) {
        CHECK(test_now() < end && gb_worker_progress(w) == 0);
        struct gb_worker_notice notice;
        int n;
        while ((n = gb_worker_next(w, &notice)) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_READY) {
                CHECK(!ready && !notice.status && !notice.has_resource);
                ready = true;
                active = wc_descriptors();
                uint64_t deadline = mode == 7 ? test_now() + 100'000'000 : test_deadline();
                CHECK(gb_worker_invoke(w, &mode, 1, deadline, &sequence) == 0);
            } else if (notice.kind == GB_WORKER_NOTICE_RESULT) {
                CHECK(!responded && !abort_on_rights && (mode == 0 || mode == 6 || mode == 10));
                CHECK(!notice.status && notice.has_resource && notice.sequence == sequence &&
                      notice.length == 9 && notice.records == 1 &&
                      !memcmp(notice.bytes + 4, "lease", 5));
                int ignored;
                CHECK(gb_worker_take_resource(w, sequence + 1, &ignored) == -ESTALE &&
                      ignored == -1);
                if (mode != 6) {
                    CHECK(gb_worker_take_resource(w, sequence, &received) == 0 && received >= 0);
                    CHECK(gb_worker_take_resource(w, sequence, &ignored) == -ENOENT &&
                          ignored == -1);
                    CHECK(fcntl(received, F_GETFD) & FD_CLOEXEC);
                }
                responded = true;
                if (mode != 6)
                    CHECK(gb_worker_shutdown(w, test_deadline()) == 0);
            } else if (notice.kind == GB_WORKER_NOTICE_FAILED)
                failed = true;
            else if (notice.kind == GB_WORKER_NOTICE_CLOSED)
                closed = true;
        }
        CHECK(n == 0);
        if (!closed)
            rw_poll(r, w, active, abort_on_rights ? &aborted : nullptr);
    }
    CHECK(ready && responded == (!abort_on_rights && (mode == 0 || mode == 6 || mode == 10)));
    CHECK(!abort_on_rights || aborted);
    CHECK((mode == 0 || mode == 10) && !abort_on_rights ? !failed : failed);
    if (mode == 6)
        CHECK(gb_worker_take_resource(w, sequence, &received) == 0 && received >= 0);
    CHECK(gb_worker_destroy(&w) == 0 && gb_reactor_destroy(&r) == 0);
    if (received >= 0) {
        char bytes[5];
        CHECK(pread(received, bytes, 5, 0) == 5 && !memcmp(bytes, "lease", 5));
        CHECK(close(received) == 0);
    }
    CHECK(wc_descriptors() == baseline);
}

static struct gb_worker_notice rw_wait_notice(struct gb_reactor *r, struct gb_worker *w,
                                              enum gb_worker_notice_kind kind)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(w) == 0);
        struct gb_worker_notice notice;
        int n = gb_worker_next(w, &notice);
        CHECK(n >= 0);
        if (n) {
            CHECK(notice.kind == kind && !notice.status);
            return notice;
        }
        rw_poll(r, w, 0, nullptr);
    }
}

static void rw_unclaimed(const char *peer)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_worker *w;
    struct gb_preparer_limits limits = {4096, 32, 64};
    CHECK(gb_worker_start_preparer(&w, r, 1, peer, &limits, test_deadline()) == 0);
    (void)rw_wait_notice(r, w, GB_WORKER_NOTICE_READY);
    unsigned active = wc_descriptors();
    uint8_t mode = 0;
    uint64_t sequence, ignored;
    CHECK(gb_worker_invoke(w, &mode, 1, test_deadline(), &sequence) == 0);
    CHECK(rw_wait_notice(r, w, GB_WORKER_NOTICE_RESULT).has_resource &&
          wc_descriptors() == active + 1);
    CHECK(gb_worker_invoke(w, &mode, 33, test_deadline(), &ignored) == -EMSGSIZE);
    CHECK(gb_worker_invoke(w, &mode, 1, 0, &ignored) == -EINVAL && wc_descriptors() == active + 1);
    uint8_t *input;
    CHECK(gb_worker_prepare_invoke(w, 1, test_deadline(), &input, &ignored) == 0);
    *input = 0;
    CHECK(gb_worker_abort_invoke(w) == 0 && wc_descriptors() == active + 1);
    int fd;
    CHECK(gb_worker_take_resource(w, sequence, &fd) == 0 && close(fd) == 0 &&
          wc_descriptors() == active);
    CHECK(gb_worker_invoke(w, &mode, 1, test_deadline(), &sequence) == 0);
    CHECK(rw_wait_notice(r, w, GB_WORKER_NOTICE_RESULT).has_resource &&
          wc_descriptors() == active + 1);
    uint64_t previous = sequence;
    CHECK(gb_worker_invoke(w, &mode, 1, test_deadline(), &sequence) == 0 &&
          wc_descriptors() == active);
    CHECK(gb_worker_take_resource(w, previous, &fd) == -ESTALE && fd == -1);
    CHECK(rw_wait_notice(r, w, GB_WORKER_NOTICE_RESULT).has_resource &&
          wc_descriptors() == active + 1);
    CHECK(gb_worker_shutdown(w, test_deadline()) == 0 && wc_descriptors() == active);
    (void)rw_wait_notice(r, w, GB_WORKER_NOTICE_CLOSED);
    CHECK(gb_worker_destroy(&w) == 0 && gb_reactor_destroy(&r) == 0 &&
          wc_descriptors() == baseline);
}

static void rw_early_reply(const char *peer)
{
    unsigned baseline = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_worker *w;
    struct gb_preparer_limits limits = {4096, 4 * 1024 * 1024 + 1, 64};
    CHECK(gb_worker_start_preparer(&w, r, 1, peer, &limits, test_deadline()) == 0);
    (void)rw_wait_notice(r, w, GB_WORKER_NOTICE_READY);
    uint8_t *input = calloc(1, 4 * 1024 * 1024), mode = 12;
    CHECK(input);
    uint64_t sequence;
    CHECK(gb_worker_invoke_borrowed(w, &mode, 1, input, 4 * 1024 * 1024, test_now() + 100'000'000,
                                    &sequence) == 0);
    bool failed = false, closed = false;
    uint64_t end = test_deadline();
    while (!closed) {
        CHECK(test_now() < end && gb_worker_progress(w) == 0);
        struct gb_worker_notice notice;
        int n;
        while ((n = gb_worker_next(w, &notice)) > 0) {
            CHECK(!notice.has_resource);
            if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                CHECK(!failed && notice.status == -ETIMEDOUT);
                failed = true;
                CHECK(gb_worker_destroy(&w) == -EBUSY);
            } else {
                CHECK(notice.kind == GB_WORKER_NOTICE_CLOSED && notice.status == -ETIMEDOUT);
                closed = true;
            }
        }
        CHECK(!n);
        if (!closed)
            rw_poll(r, w, 0, nullptr);
    }
    CHECK(failed);
    int fd;
    CHECK(gb_worker_take_resource(w, sequence, &fd) == -ESTALE && fd == -1);
    free(input);
    CHECK(gb_worker_destroy(&w) == 0 && gb_reactor_destroy(&r) == 0 &&
          wc_descriptors() == baseline);
}

static void run_resource_worker(const char *resource_peer)
{
    for (uint8_t mode = 0; mode <= 11; ++mode)
        rw_run(resource_peer, mode, false);
    rw_run(resource_peer, 0, true);
    rw_unclaimed(resource_peer);
    rw_early_reply(resource_peer);
}

static struct gb_worker_notice wi_await(struct gb_reactor *r, struct gb_worker *w,
                                        enum gb_worker_notice_kind kind,
                                        struct gb_worker_input *input)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(w) == 0);
        struct gb_worker_notice notice;
        int n = gb_worker_next(w, &notice);
        CHECK(n >= 0);
        if (n) {
            if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                CHECK(kind == GB_WORKER_NOTICE_CLOSED && notice.status < 0);
                if (input)
                    CHECK(gb_worker_input_pending(input) == 1 &&
                          gb_worker_input_destroy(&input) == -EBUSY);
                continue;
            }
            CHECK(notice.kind == kind);
            if (kind != GB_WORKER_NOTICE_CLOSED)
                CHECK(!notice.status);
            return notice;
        }
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void run_worker_input(const char *worker_bin, const char *echo_wasm,
                             const char *resource_peer)
{
    unsigned before = wc_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    int module = open(echo_wasm, O_RDONLY | O_CLOEXEC);
    struct gb_worker *worker;
    struct gb_wasm_limits limits = {.stack_bytes = 65536,
                                    .max_memory_pages = 256,
                                    .max_input_bytes = 4 * 1024 * 1024,
                                    .max_output_bytes = 4 * 1024 * 1024 + 4};
    CHECK(module >= 0 &&
          gb_worker_start(&worker, r, 1, worker_bin, module, &limits, test_deadline()) == 0 &&
          close(module) == 0);
    struct gb_worker_input *input = nullptr, *other = nullptr;
    uint64_t sequence = 999;
    CHECK(gb_worker_input_prepare(&input, worker, 1, test_deadline(), &sequence) == -EBUSY &&
          !input && sequence == 999);
    (void)wi_await(r, worker, GB_WORKER_NOTICE_READY, nullptr);
    uint8_t *source = malloc(limits.max_input_bytes), *expected = malloc(limits.max_input_bytes);
    CHECK(source && expected);
    for (uint32_t i = 0; i < limits.max_input_bytes; ++i)
        source[i] = (uint8_t)(i * 17u + i / 1024);
    const uint32_t counts[] = {0, 1, 2, 16, 17, 18, 1025, 4097, 67};
    for (unsigned test = 0; test < sizeof(counts) / sizeof(counts[0]); ++test) {
        uint32_t count = counts[test], length = 0;
        CHECK(gb_worker_input_prepare(&input, worker, count, test_deadline(), &sequence) == 0 &&
              !gb_worker_input_pending(input));
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t n = test == 8 ? (i == count - 1 ? 1u : 63000u) : test == 7 ? 1u : 33u + i % 29;
            uint32_t offset = test == 8 ? length : (i * 13) % (limits.max_input_bytes - n);
            CHECK(n <= limits.max_input_bytes - length);
            CHECK(gb_worker_input_append(input, nullptr, 0) == 0 &&
                  gb_worker_input_append(input, source + offset, n) == 0);
            memcpy(expected + length, source + offset, n);
            length += n;
        }
        uint64_t rejected = 777;
        CHECK(gb_worker_input_prepare(&input, worker, count, 0, &rejected) == -EINVAL &&
              rejected == 777);
        CHECK(gb_worker_input_append(input, nullptr, 1) == -EINVAL);
        CHECK(gb_worker_input_commit(input) == 0 && gb_worker_input_pending(input) == 1 &&
              gb_worker_input_destroy(&input) == -EBUSY);
        CHECK(gb_worker_input_prepare(&input, worker, count, test_deadline(), &rejected) ==
                  -EBUSY &&
              gb_worker_input_append(input, source, 1) == -EBUSY);
        struct gb_worker_notice notice = wi_await(r, worker, GB_WORKER_NOTICE_RESULT, input);
        CHECK(notice.sequence == sequence && notice.records == 1 && notice.length == length + 4 &&
              !memcmp(notice.bytes + 4, expected, length) && gb_worker_input_pending(input) == 0);
        CHECK(gb_worker_input_prepare(&input, worker, 1, test_deadline(), &sequence) == 0 &&
              gb_worker_input_append(input, notice.bytes, notice.length) == -EINVAL);
    }
    CHECK(gb_worker_input_prepare(&input, worker, 1, test_deadline(), &sequence) == 0 &&
          gb_worker_input_append(input, source, 1) == 0);
    uint64_t competing;
    CHECK(gb_worker_input_prepare(&other, worker, 1, test_deadline(), &competing) == 0 &&
          sequence == competing && gb_worker_input_append(other, source + 1, 1) == 0 &&
          gb_worker_input_commit(other) == 0 && gb_worker_input_commit(input) == -ESTALE);
    (void)wi_await(r, worker, GB_WORKER_NOTICE_RESULT, other);
    CHECK(gb_worker_input_commit(input) == -ESTALE && gb_worker_input_destroy(&other) == 0);
    CHECK(gb_worker_input_prepare(&input, worker, 1, test_deadline(), &sequence) == 0 &&
          gb_worker_input_append(input, source, limits.max_input_bytes) == 0 &&
          gb_worker_input_append(input, source, 1) == -EMSGSIZE &&
          gb_worker_input_commit(input) == 0);
    CHECK(gb_worker_abort(worker, -ECANCELED) == 0 && gb_worker_input_pending(input) == 1);
    struct gb_worker_notice closed = wi_await(r, worker, GB_WORKER_NOTICE_CLOSED, input);
    CHECK(closed.status == -ECANCELED && gb_worker_input_pending(input) == 0);
    memset(source, 0xa5, limits.max_input_bytes);
    CHECK(gb_worker_destroy(&worker) == 0 && gb_worker_input_destroy(&input) == 0);

    struct gb_preparer_limits preparation = {4096, limits.max_input_bytes, 64};
    CHECK(gb_worker_start_preparer(&worker, r, 2, resource_peer, &preparation, test_deadline()) ==
          0);
    (void)wi_await(r, worker, GB_WORKER_NOTICE_READY, nullptr);
    source[0] = 12;
    CHECK(gb_worker_input_prepare(&input, worker, 2, test_now() + 100'000'000, &sequence) == 0 &&
          gb_worker_input_append(input, source, 1) == 0 &&
          gb_worker_input_append(input, source + 1, limits.max_input_bytes - 1) == 0 &&
          gb_worker_input_commit(input) == 0);
    closed = wi_await(r, worker, GB_WORKER_NOTICE_CLOSED, input);
    CHECK(closed.status == -ETIMEDOUT && !gb_worker_input_pending(input) &&
          gb_worker_destroy(&worker) == 0 && gb_worker_input_destroy(&input) == 0);
    free(source);
    free(expected);
    CHECK(gb_reactor_destroy(&r) == 0 && wc_descriptors() == before);
}

/* ==========================================================================
 * 17. compiler_test (explicit cold compile, cache miss/hit, corrupt self-heal,
 *     backend authority & CPU affinity authority)
 * ========================================================================== */

static struct gb_reactor *comp_reactor;
static const char *comp_compiler, *comp_runtime, *comp_fixtures;
static int comp_cache;
static uint64_t comp_epoch = 1;
static struct gb_wasm_limits comp_limits = {.stack_bytes = 65536,
                                            .max_memory_pages = 2,
                                            .max_input_bytes = 100000,
                                            .max_output_bytes = 100004};

static struct gb_worker_notice comp_await(struct gb_worker *worker, enum gb_worker_notice_kind kind)
{
    uint64_t deadline = test_now() + UINT64_C(30'000'000'000);
    for (;;) {
        struct gb_worker_notice notice;
        int next;
        while ((next = gb_worker_next(worker, &notice)) > 0) {
            if (notice.kind == kind)
                return notice;
            if (notice.kind == GB_WORKER_NOTICE_FAILED && kind == GB_WORKER_NOTICE_CLOSED)
                continue;
            CHECK(false);
        }
        CHECK(!next && test_now() < deadline);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(comp_reactor, events, 32, deadline, &count) == 0 && count);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_worker_accept(events[i].context, &events[i]) == 0);
    }
}

static void comp_close_worker(struct gb_worker **worker, bool graceful, int status)
{
    if (graceful)
        CHECK(gb_worker_shutdown(*worker, test_deadline()) == 0);
    struct gb_worker_notice notice = comp_await(*worker, GB_WORKER_NOTICE_CLOSED);
    CHECK(notice.status == status);
    CHECK(notice.usage.available && notice.usage.peak_rss_kib);
    CHECK(gb_worker_destroy(worker) == 0 && !*worker);
}

static int comp_compile(const char *name, const struct gb_wasm_limits *grant, int status, bool hit,
                        uint8_t key[32], int *cache_error)
{
    char path[4096];
    CHECK(snprintf(path, sizeof(path), "%s/%s.wasm", comp_fixtures, name) < (int)sizeof(path));
    int source = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(source >= 0);
    struct gb_content_id expected;
    if (!status)
        CHECK(!gb_content_identify(source, UINT32_MAX, &expected));
    int artifact =
        memfd_create("compiler-result", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(artifact >= 0);
    struct gb_worker *worker;
    CHECK(gb_worker_start_compiler(&worker, comp_reactor, comp_epoch++, comp_compiler, source,
                                   artifact, comp_cache, grant,
                                   test_now() + UINT64_C(30'000'000'000), true) == 0);
    CHECK(close(source) == 0);
    struct gb_worker_notice notice = comp_await(worker, GB_WORKER_NOTICE_READY);
    CHECK(notice.status == status);
    if (!status) {
        CHECK(notice.records == 1 && notice.length == 84 && gb_get_u32(notice.bytes) == 80);
        CHECK(expected.size == gb_get_u32(notice.bytes + 44) &&
              !memcmp(expected.bytes, notice.bytes + 52, sizeof(expected.bytes)));
        CHECK(gb_get_u32(notice.bytes + 36) == (uint32_t)hit);
        CHECK(gb_get_u32(notice.bytes + 44) > 8 && gb_get_u32(notice.bytes + 48) > 8);
        memcpy(key, notice.bytes + 4, 32);
        *cache_error = (int32_t)gb_get_u32(notice.bytes + 40);
        uint64_t sequence;
        CHECK(gb_worker_invoke(worker, nullptr, 0, test_deadline(), &sequence) == -ENOTSUP);
        int seals = fcntl(artifact, F_GET_SEALS);
        int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
        CHECK(seals >= 0 && (seals & required) == required);
    }
    comp_close_worker(&worker, !status, status);
    return artifact;
}

static struct gb_worker *comp_start(int artifact, const struct gb_wasm_limits *grant,
                                    uint64_t budget)
{
    struct gb_worker *worker;
    CHECK(gb_worker_start_aot(&worker, comp_reactor, comp_epoch++, comp_runtime, artifact, grant,
                              test_now() + budget) == 0);
    return worker;
}

static void comp_copy_file(const char *from, const char *to)
{
    int source = open(from, O_RDONLY | O_CLOEXEC);
    int target = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0500);
    CHECK(source >= 0 && target >= 0);
    uint8_t bytes[65536];
    for (;;) {
        ssize_t count = read(source, bytes, sizeof(bytes));
        if (count < 0 && errno == EINTR)
            continue;
        CHECK(count >= 0);
        if (!count)
            break;
        size_t written = 0;
        while (written < (size_t)count) {
            ssize_t result = write(target, bytes + written, (size_t)count - written);
            if (result < 0 && errno == EINTR)
                continue;
            CHECK(result > 0);
            written += (size_t)result;
        }
    }
    CHECK(close(source) == 0 && close(target) == 0);
}

static void comp_backend_authority(const char *bad_backend)
{
    const char *real_compiler = comp_compiler;
    char bundle[] = "/tmp/gaybar-compiler-bundle-XXXXXX";
    CHECK(mkdtemp(bundle));
    char executable[512], backend[512];
    CHECK(snprintf(executable, sizeof(executable), "%s/gaybar-compiler", bundle) <
          (int)sizeof(executable));
    CHECK(snprintf(backend, sizeof(backend), "%s/libgaybar-codegen.so", bundle) <
          (int)sizeof(backend));
    comp_copy_file(real_compiler, executable);
    uint8_t key[32];
    int cache_error;
    comp_compiler = executable;
    int artifact = comp_compile("compute", &comp_limits, -ELIBACC, false, key, &cache_error);
    CHECK(close(artifact) == 0);
    comp_compiler = real_compiler;
    artifact = comp_compile("compute", &comp_limits, 0, false, key, &cache_error);
    CHECK(!cache_error && close(artifact) == 0);
    comp_compiler = executable;
    artifact = comp_compile("compute", &comp_limits, 0, true, key, &cache_error);
    CHECK(!cache_error && close(artifact) == 0);
    comp_copy_file(bad_backend, backend);
    artifact = comp_compile("wrong_abi", &comp_limits, -ELIBBAD, false, key, &cache_error);
    CHECK(close(artifact) == 0);
    comp_compiler = real_compiler;
    CHECK(unlink(backend) == 0 && unlink(executable) == 0 && rmdir(bundle) == 0);
}

static void comp_cpu_authority(void)
{
    struct gb_affinity original;
    CHECK(gb_affinity_get(&original) == 0);
    if (CPU_COUNT_S(original.bytes, original.mask) > 1) {
        cpu_set_t *one = calloc(1, original.bytes);
        CHECK(one);
        for (size_t cpu = 0; cpu < original.bytes * 8; ++cpu) {
            if (CPU_ISSET_S(cpu, original.bytes, original.mask)) {
                CPU_SET_S(cpu, original.bytes, one);
                break;
            }
        }
        CHECK(sched_setaffinity(0, original.bytes, one) == 0);
        uint8_t key[32];
        int cache_error;
        int artifact = comp_compile("boundary", &comp_limits, 0, false, key, &cache_error);
        CHECK(!cache_error && sched_setaffinity(0, original.bytes, original.mask) == 0);
        struct gb_worker *worker = comp_start(artifact, &comp_limits, 5'000'000'000);
        struct gb_worker_notice notice = comp_await(worker, GB_WORKER_NOTICE_READY);
        CHECK(notice.status == -EXDEV && notice.diagnostic.stage == GB_WASM_ARTIFACT);
        comp_close_worker(&worker, false, -EXDEV);
        CHECK(sched_setaffinity(0, original.bytes, one) == 0);
        worker = comp_start(artifact, &comp_limits, 5'000'000'000);
        CHECK(sched_setaffinity(0, original.bytes, original.mask) == 0 && close(artifact) == 0);
        CHECK(comp_await(worker, GB_WORKER_NOTICE_READY).status == 0);
        comp_close_worker(&worker, true, 0);
        free(one);
    }
    gb_affinity_free(&original);
}

static void run_compiler(const char *compiler_bin, const char *worker_bin, const char *wasm_dir,
                         const char *bad_backend)
{
    comp_compiler = compiler_bin;
    comp_runtime = worker_bin;
    comp_fixtures = wasm_dir;
    comp_epoch = 1;
    unsigned descriptors = wc_descriptors();
    char directory[] = "/tmp/gaybar-compiler-XXXXXX";
    CHECK(mkdtemp(directory));
    comp_cache = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(comp_cache >= 0);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&comp_reactor, &config, &diagnostic) == 0);
    uint8_t key[32], cached_key[32];
    int cache_error;
    int artifact = comp_compile("boundary", &comp_limits, 0, false, key, &cache_error);
    CHECK(!cache_error);
    int cached = comp_compile("boundary", &comp_limits, 0, true, cached_key, &cache_error);
    CHECK(!cache_error && !memcmp(key, cached_key, 32));
    CHECK(close(cached) == 0);
    struct gb_worker *healthy = comp_start(artifact, &comp_limits, 5'000'000'000);
    CHECK(close(artifact) == 0 && comp_await(healthy, GB_WORKER_NOTICE_READY).status == 0);
    uint8_t *input = malloc(100000);
    CHECK(input);
    for (uint32_t i = 0; i < 100000; ++i)
        input[i] = (uint8_t)i;
    uint64_t sequence;
    CHECK(gb_worker_invoke(healthy, input, 100000, test_deadline(), &sequence) == 0);
    struct gb_worker_notice notice = comp_await(healthy, GB_WORKER_NOTICE_RESULT);
    CHECK(!notice.status && notice.length == 100004 && !memcmp(notice.bytes + 4, input, 100000));
    free(input);

    char name[69];
    gb_artifact_name(key, name);
    CHECK(fchmodat(comp_cache, name, 0600, 0) == 0);
    int corrupt = openat(comp_cache, name, O_WRONLY | O_CLOEXEC);
    CHECK(corrupt >= 0 && pwrite(corrupt, "x", 1, 0) == 1 && fchmod(corrupt, 0400) == 0 &&
          close(corrupt) == 0);
    artifact = comp_compile("boundary", &comp_limits, 0, false, cached_key, &cache_error);
    CHECK(cache_error == -ENOEXEC && !memcmp(key, cached_key, 32) && close(artifact) == 0);
    uint8_t counter = 6;
    CHECK(gb_worker_invoke(healthy, &counter, 1, test_deadline(), &sequence) == 0);
    notice = comp_await(healthy, GB_WORKER_NOTICE_RESULT);
    CHECK(!notice.status && notice.length == 8 && gb_get_u32(notice.bytes + 4) == 1);
    artifact = comp_compile("spin", &comp_limits, 0, false, key, &cache_error);
    struct gb_worker *spinner = comp_start(artifact, &comp_limits, 5'000'000'000);
    CHECK(close(artifact) == 0 && comp_await(spinner, GB_WORKER_NOTICE_READY).status == 0);
    CHECK(gb_worker_invoke(spinner, nullptr, 0, test_now() + 30'000'000, &sequence) == 0);
    CHECK(gb_worker_invoke(healthy, &counter, 1, test_deadline(), &sequence) == 0);
    notice = comp_await(healthy, GB_WORKER_NOTICE_RESULT);
    CHECK(!notice.status && gb_get_u32(notice.bytes + 4) == 2);
    comp_close_worker(&spinner, false, -ETIMEDOUT);
    uint8_t trap = 3;
    CHECK(gb_worker_invoke(healthy, &trap, 1, test_deadline(), &sequence) == 0);
    notice = comp_await(healthy, GB_WORKER_NOTICE_RESULT);
    CHECK(notice.status == -EFAULT && !notice.length);
    comp_close_worker(&healthy, false, -EFAULT);
    artifact = comp_compile("start_spin", &comp_limits, 0, false, key, &cache_error);
    spinner = comp_start(artifact, &comp_limits, 30'000'000);
    CHECK(close(artifact) == 0);
    comp_close_worker(&spinner, false, -ETIMEDOUT);
    struct gb_wasm_limits clock_grant = comp_limits;
    clock_grant.capabilities = GB_WASM_CAP_MONOTONIC;
    artifact = comp_compile("clock", &clock_grant, 0, false, key, &cache_error);
    healthy = comp_start(artifact, &comp_limits, 5'000'000'000);
    CHECK(close(artifact) == 0 && comp_await(healthy, GB_WORKER_NOTICE_READY).status == -EPERM);
    comp_close_worker(&healthy, false, -EPERM);
    artifact = comp_compile("clock", &comp_limits, -EPERM, true, key, &cache_error);
    CHECK(close(artifact) == 0);
    artifact = comp_compile("forbidden_import", &comp_limits, -EPERM, false, key, &cache_error);
    CHECK(close(artifact) == 0);
    artifact = comp_compile("oversized_memory", &comp_limits, -EFBIG, false, key, &cache_error);
    CHECK(close(artifact) == 0);
    comp_backend_authority(bad_backend);
    comp_cpu_authority();
    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(comp_reactor, &stats) == 0 && !stats.sources && !stats.operations);
    CHECK(gb_reactor_destroy(&comp_reactor) == 0);
    gb_test_wipe_dir(comp_cache);
    CHECK(close(comp_cache) == 0 && rmdir(directory) == 0);
    CHECK(wc_descriptors() == descriptors);
}

int main(void)
{
    char worker_bin[4096], compiler_bin[4096], wasm_dir[4096];
    char peer_bin[4096], resource_peer[4096], render_peer[4096], bad_backend[4096], echo_wasm[4096];

    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(wasm_dir, sizeof(wasm_dir), "tests/wasm");
    gb_test_build_path(peer_bin, sizeof(peer_bin), "tests/worker-peer");
    gb_test_build_path(resource_peer, sizeof(resource_peer), "tests/resource-peer");
    gb_test_build_path(render_peer, sizeof(render_peer), "tests/render-peer");
    gb_test_build_path(bad_backend, sizeof(bad_backend), "tests/bad-codegen.so");
    gb_test_build_path(echo_wasm, sizeof(echo_wasm), "tests/wasm/input_echo.wasm");

    run_host_cpu();
    run_cpu_profile();
    run_artifact();
    run_cache_fault();
    run_send_resource();
    run_receive_resource();
    run_message();
    run_worker_input_cursor();
    run_runtime(wasm_dir);
    run_supervisor(worker_bin, peer_bin, wasm_dir);
    run_supervisor_group(worker_bin, compiler_bin, wasm_dir);
    run_supervisor_fault(worker_bin, wasm_dir, resource_peer);
    run_worker_resource(render_peer);
    run_worker_resource_fault(render_peer);
    run_resource_worker(resource_peer);
    run_worker_input(worker_bin, echo_wasm, resource_peer);
    run_compiler(compiler_bin, worker_bin, wasm_dir, bad_backend);

    puts("worker compiler suite: host CPU/profile, sealed artifacts, cache faults/eviction, "
         "SCM_RIGHTS framing, gather cursors, WAMR runtime, pidfd supervision, shared worker "
         "groups, resource leases and supervised AOT compilation passed");
    return 0;
}
