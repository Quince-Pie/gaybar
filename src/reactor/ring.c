#include "ring.h"
#include "syscalls.h"

#include <errno.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;

static uint32_t acquire(const uint32_t *value)
{
    /* The Linux mmap ABI contains plain u32 words. These compiler operations
     * implement its acquire/release protocol without changing the ABI type. */
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
}

static void release(uint32_t *value, uint32_t next)
{
    __atomic_store_n(value, next, __ATOMIC_RELEASE);
}

static int owned(const struct gb_ring *ring)
{
    if (!ring || ring->fd < 0 || !ring->owner)
        return -EINVAL;
    if (ring->owner != &owner_cookie)
        return -EXDEV;
    return ring->broken;
}

struct gb_ring_config gb_ring_default_config(void)
{
    return (struct gb_ring_config){.sq_entries = 64,
                                   .cq_entries = 256,
                                   .work = GB_RING_DEFER,
                                   .register_fd = true,
                                   .register_wait = false,
                                   .no_iowait = true};
}

const char *gb_ring_stage_name(enum gb_ring_stage stage)
{
    static const char *const names[] = {"reactor allocation",
                                        "Linux 6.18 platform",
                                        "io_uring setup",
                                        "required features",
                                        "ring mapping",
                                        "required operations",
                                        "registered wait region",
                                        "registered ring descriptor",
                                        "ring enable",
                                        "ready"};
    return (unsigned)stage < sizeof(names) / sizeof(names[0]) ? names[stage] : "unknown";
}

const char *gb_ring_opcode_name(uint8_t opcode)
{
    static const char *const ops[] = {
        [IORING_OP_NOP] = "IORING_OP_NOP",
        [IORING_OP_READV] = "IORING_OP_READV",
        [IORING_OP_WRITEV] = "IORING_OP_WRITEV",
        [IORING_OP_FSYNC] = "IORING_OP_FSYNC",
        [IORING_OP_READ_FIXED] = "IORING_OP_READ_FIXED",
        [IORING_OP_WRITE_FIXED] = "IORING_OP_WRITE_FIXED",
        [IORING_OP_POLL_ADD] = "IORING_OP_POLL_ADD",
        [IORING_OP_POLL_REMOVE] = "IORING_OP_POLL_REMOVE",
        [IORING_OP_SYNC_FILE_RANGE] = "IORING_OP_SYNC_FILE_RANGE",
        [IORING_OP_SENDMSG] = "IORING_OP_SENDMSG",
        [IORING_OP_RECVMSG] = "IORING_OP_RECVMSG",
        [IORING_OP_TIMEOUT] = "IORING_OP_TIMEOUT",
        [IORING_OP_TIMEOUT_REMOVE] = "IORING_OP_TIMEOUT_REMOVE",
        [IORING_OP_ACCEPT] = "IORING_OP_ACCEPT",
        [IORING_OP_ASYNC_CANCEL] = "IORING_OP_ASYNC_CANCEL",
        [IORING_OP_LINK_TIMEOUT] = "IORING_OP_LINK_TIMEOUT",
        [IORING_OP_CONNECT] = "IORING_OP_CONNECT",
        [IORING_OP_FALLOCATE] = "IORING_OP_FALLOCATE",
        [IORING_OP_OPENAT] = "IORING_OP_OPENAT",
        [IORING_OP_CLOSE] = "IORING_OP_CLOSE",
        [IORING_OP_FILES_UPDATE] = "IORING_OP_FILES_UPDATE",
        [IORING_OP_STATX] = "IORING_OP_STATX",
        [IORING_OP_READ] = "IORING_OP_READ",
        [IORING_OP_WRITE] = "IORING_OP_WRITE",
        [IORING_OP_FADVISE] = "IORING_OP_FADVISE",
        [IORING_OP_MADVISE] = "IORING_OP_MADVISE",
        [IORING_OP_SEND] = "IORING_OP_SEND",
        [IORING_OP_RECV] = "IORING_OP_RECV",
        [IORING_OP_OPENAT2] = "IORING_OP_OPENAT2",
        [IORING_OP_EPOLL_CTL] = "IORING_OP_EPOLL_CTL",
        [IORING_OP_SPLICE] = "IORING_OP_SPLICE",
        [IORING_OP_PROVIDE_BUFFERS] = "IORING_OP_PROVIDE_BUFFERS",
        [IORING_OP_REMOVE_BUFFERS] = "IORING_OP_REMOVE_BUFFERS",
        [IORING_OP_TEE] = "IORING_OP_TEE",
        [IORING_OP_SHUTDOWN] = "IORING_OP_SHUTDOWN",
        [IORING_OP_RENAMEAT] = "IORING_OP_RENAMEAT",
        [IORING_OP_UNLINKAT] = "IORING_OP_UNLINKAT",
        [IORING_OP_MKDIRAT] = "IORING_OP_MKDIRAT",
        [IORING_OP_SYMLINKAT] = "IORING_OP_SYMLINKAT",
        [IORING_OP_LINKAT] = "IORING_OP_LINKAT",
        [IORING_OP_MSG_RING] = "IORING_OP_MSG_RING",
        [IORING_OP_FSETXATTR] = "IORING_OP_FSETXATTR",
        [IORING_OP_SETXATTR] = "IORING_OP_SETXATTR",
        [IORING_OP_FGETXATTR] = "IORING_OP_FGETXATTR",
        [IORING_OP_GETXATTR] = "IORING_OP_GETXATTR",
        [IORING_OP_SOCKET] = "IORING_OP_SOCKET",
        [IORING_OP_URING_CMD] = "IORING_OP_URING_CMD",
        [IORING_OP_SEND_ZC] = "IORING_OP_SEND_ZC",
        [IORING_OP_SENDMSG_ZC] = "IORING_OP_SENDMSG_ZC",
        [IORING_OP_READ_MULTISHOT] = "IORING_OP_READ_MULTISHOT",
        [IORING_OP_WAITID] = "IORING_OP_WAITID",
        [IORING_OP_FUTEX_WAIT] = "IORING_OP_FUTEX_WAIT",
        [IORING_OP_FUTEX_WAKE] = "IORING_OP_FUTEX_WAKE",
        [IORING_OP_FUTEX_WAITV] = "IORING_OP_FUTEX_WAITV",
        [IORING_OP_FIXED_FD_INSTALL] = "IORING_OP_FIXED_FD_INSTALL",
        [IORING_OP_FTRUNCATE] = "IORING_OP_FTRUNCATE",
        [IORING_OP_BIND] = "IORING_OP_BIND",
        [IORING_OP_LISTEN] = "IORING_OP_LISTEN",
        [IORING_OP_RECV_ZC] = "IORING_OP_RECV_ZC",
        [IORING_OP_EPOLL_WAIT] = "IORING_OP_EPOLL_WAIT",
        [IORING_OP_READV_FIXED] = "IORING_OP_READV_FIXED",
        [IORING_OP_WRITEV_FIXED] = "IORING_OP_WRITEV_FIXED",
        [IORING_OP_PIPE] = "IORING_OP_PIPE",
    };
    if (opcode < sizeof(ops) / sizeof(ops[0]) && ops[opcode])
        return ops[opcode];
    return "IORING_OP_UNKNOWN";
}

size_t gb_ring_format_diagnostic(const struct gb_ring_diagnostic *diagnostic, char *buf, size_t cap)
{
    if (!buf || !cap)
        return 0;
    buf[0] = '\0';
    int written = 0;
    if (!diagnostic) {
        written = snprintf(buf, cap, "unknown io_uring initialization failure");
    } else if (diagnostic->stage == GB_RING_READY) {
        written = snprintf(buf, cap, "io_uring ready");
    } else if (diagnostic->stage == GB_RING_PLATFORM) {
        struct utsname u = {};
        if (!uname(&u))
            written = snprintf(buf, cap, "Linux 6.18+ io_uring required (running %s %s on %s)",
                               u.sysname, u.release, u.machine);
        else
            written = snprintf(buf, cap, "Linux 6.18+ io_uring required (%d)", diagnostic->error);
    } else if (diagnostic->stage == GB_RING_FEATURES) {
        static const struct {
            uint32_t bit;
            const char *name;
        } feats[] = {
            {IORING_FEAT_SINGLE_MMAP, "IORING_FEAT_SINGLE_MMAP"},
            {IORING_FEAT_NODROP, "IORING_FEAT_NODROP"},
            {IORING_FEAT_SUBMIT_STABLE, "IORING_FEAT_SUBMIT_STABLE"},
            {IORING_FEAT_RW_CUR_POS, "IORING_FEAT_RW_CUR_POS"},
            {IORING_FEAT_CUR_PERSONALITY, "IORING_FEAT_CUR_PERSONALITY"},
            {IORING_FEAT_FAST_POLL, "IORING_FEAT_FAST_POLL"},
            {IORING_FEAT_POLL_32BITS, "IORING_FEAT_POLL_32BITS"},
            {IORING_FEAT_SQPOLL_NONFIXED, "IORING_FEAT_SQPOLL_NONFIXED"},
            {IORING_FEAT_EXT_ARG, "IORING_FEAT_EXT_ARG"},
            {IORING_FEAT_NATIVE_WORKERS, "IORING_FEAT_NATIVE_WORKERS"},
            {IORING_FEAT_RSRC_TAGS, "IORING_FEAT_RSRC_TAGS"},
            {IORING_FEAT_CQE_SKIP, "IORING_FEAT_CQE_SKIP"},
            {IORING_FEAT_LINKED_FILE, "IORING_FEAT_LINKED_FILE"},
            {IORING_FEAT_REG_REG_RING, "IORING_FEAT_REG_REG_RING"},
            {IORING_FEAT_RECVSEND_BUNDLE, "IORING_FEAT_RECVSEND_BUNDLE"},
            {IORING_FEAT_MIN_TIMEOUT, "IORING_FEAT_MIN_TIMEOUT"},
            {IORING_FEAT_RW_ATTR, "IORING_FEAT_RW_ATTR"},
            {IORING_FEAT_NO_IOWAIT, "IORING_FEAT_NO_IOWAIT"},
        };
        char names[256] = {};
        size_t pos = 0;
        uint32_t rem = diagnostic->missing_features;
        for (size_t i = 0; i < sizeof(feats) / sizeof(feats[0]); ++i) {
            if (!(rem & feats[i].bit))
                continue;
            rem &= ~feats[i].bit;
            int n =
                snprintf(names + pos, sizeof(names) - pos, "%s%s", pos ? "|" : "", feats[i].name);
            if (n > 0)
                pos = (size_t)n >= sizeof(names) - pos ? sizeof(names) - 1 : pos + (size_t)n;
        }
        if (rem) {
            int n = snprintf(names + pos, sizeof(names) - pos, "%s0x%x", pos ? "|" : "", rem);
            if (n > 0)
                pos = (size_t)n >= sizeof(names) - pos ? sizeof(names) - 1 : pos + (size_t)n;
        }
        written = snprintf(buf, cap, "io_uring missing required Linux 6.18 feature(s): %s (0x%x)",
                           pos ? names : "unknown", diagnostic->missing_features);
    } else if (diagnostic->stage == GB_RING_PROBE && diagnostic->error == -EOPNOTSUPP) {
        written = snprintf(buf, cap, "io_uring probe missing required operation %s (opcode %u)",
                           gb_ring_opcode_name(diagnostic->missing_opcode),
                           (unsigned)diagnostic->missing_opcode);
    } else {
        const char *err = diagnostic->error < 0 && diagnostic->error >= -4095
                              ? strerror(-diagnostic->error)
                              : "native transport error";
        if (diagnostic->stage == GB_RING_SETUP &&
            (diagnostic->error == -EPERM || diagnostic->error == -EACCES ||
             diagnostic->error == -ENOSYS)) {
            written = snprintf(
                buf, cap,
                "io_uring_setup failed: %s (%d); check sysctl kernel.io_uring_disabled=0 and "
                "container seccomp filter",
                err, diagnostic->error);
        } else if (diagnostic->stage == GB_RING_SETUP && diagnostic->error == -ENOMEM) {
            written = snprintf(buf, cap,
                               "io_uring_setup failed: %s (%d); check RLIMIT_MEMLOCK (ulimit -l)",
                               err, diagnostic->error);
        } else {
            written = snprintf(buf, cap, "io_uring %s failed: %s (%d)",
                               gb_ring_stage_name(diagnostic->stage), err, diagnostic->error);
        }
    }
    if (written <= 0)
        return 0;
    return (size_t)written >= cap ? cap - 1 : (size_t)written;
}

static int platform_check(void)
{
    struct utsname system;
    if (uname(&system))
        return -errno;
    if (strcmp(system.sysname, "Linux"))
        return -ENOSYS;
    char *end;
    errno = 0;
    unsigned long major = strtoul(system.release, &end, 10);
    if (errno || end == system.release || *end != '.')
        return -ENOSYS;
    char *minor_start = end + 1;
    unsigned long minor = strtoul(minor_start, &end, 10);
    if (errno || end == minor_start || major < 6 || (major == 6 && minor < 18))
        return -ENOSYS;
    return 0;
}

static void unmap_all(struct gb_ring *ring)
{
    if (ring->sqes)
        (void)munmap(ring->sqes, ring->sqe_size);
    if (ring->cq_map && ring->cq_map != ring->sq_map)
        (void)munmap(ring->cq_map, ring->cq_size);
    if (ring->sq_map)
        (void)munmap(ring->sq_map, ring->sq_size);
    if (ring->wait_region)
        (void)munmap(ring->wait_region, ring->wait_size);
}

static int unregister_fd(struct gb_ring *ring)
{
    if (ring->registered_fd < 0)
        return 0;
    struct io_uring_rsrc_update update = {.offset = (uint32_t)ring->registered_fd};
    int result = gb_sys_ring_register(ring->fd, IORING_UNREGISTER_RING_FDS, &update, 1);
    if (result != 1)
        return result < 0 ? result : -EPROTO;
    ring->registered_fd = -1;
    return 0;
}

static int map_region(void **out, int fd, size_t size, off_t offset)
{
    void *map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, offset);
    if (map == MAP_FAILED)
        return -errno;
    *out = map;
    return 0;
}

static uint32_t *word_at(void *map, uint32_t offset)
{
    return (uint32_t *)((unsigned char *)map + offset);
}

static int map_ring(struct gb_ring *ring, const struct io_uring_params *params)
{
    size_t cq_payload;
    if (ckd_mul(&cq_payload, params->cq_entries, sizeof(struct io_uring_cqe)) ||
        ckd_add(&ring->cq_size, params->cq_off.cqes, cq_payload) ||
        ckd_mul(&ring->sqe_size, params->sq_entries, sizeof(struct io_uring_sqe)))
        return -EOVERFLOW;
    /* NO_SQARRAY omits the array. Map through every shared SQ word, rather than
     * treating its now-zero array offset as the length of the SQ metadata. */
    const uint32_t offsets[] = {params->sq_off.head,      params->sq_off.tail,
                                params->sq_off.ring_mask, params->sq_off.ring_entries,
                                params->sq_off.flags,     params->sq_off.dropped};
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        size_t end;
        if (ckd_add(&end, offsets[i], sizeof(uint32_t)))
            return -EOVERFLOW;
        if (end > ring->sq_size)
            ring->sq_size = end;
    }
    if (params->features & IORING_FEAT_SINGLE_MMAP) {
        if (ring->sq_size < ring->cq_size)
            ring->sq_size = ring->cq_size;
        ring->cq_size = ring->sq_size;
    }
    int result = map_region(&ring->sq_map, ring->fd, ring->sq_size, IORING_OFF_SQ_RING);
    if (result < 0)
        return result;
    if (params->features & IORING_FEAT_SINGLE_MMAP)
        ring->cq_map = ring->sq_map;
    else if ((result = map_region(&ring->cq_map, ring->fd, ring->cq_size, IORING_OFF_CQ_RING)) < 0)
        return result;
    void *sqes = nullptr;
    result = map_region(&sqes, ring->fd, ring->sqe_size, IORING_OFF_SQES);
    if (result < 0)
        return result;
    ring->sqes = sqes;
    ring->cqes = (void *)((unsigned char *)ring->cq_map + params->cq_off.cqes);
    ring->sq_head = word_at(ring->sq_map, params->sq_off.head);
    ring->sq_tail = word_at(ring->sq_map, params->sq_off.tail);
    ring->sq_flags = word_at(ring->sq_map, params->sq_off.flags);
    ring->sq_dropped = word_at(ring->sq_map, params->sq_off.dropped);
    ring->cq_head = word_at(ring->cq_map, params->cq_off.head);
    ring->cq_tail = word_at(ring->cq_map, params->cq_off.tail);
    ring->cq_overflow = word_at(ring->cq_map, params->cq_off.overflow);
    ring->sq_entries = params->sq_entries;
    ring->cq_entries = params->cq_entries;
    ring->sq_mask = *word_at(ring->sq_map, params->sq_off.ring_mask);
    ring->cq_mask = *word_at(ring->cq_map, params->cq_off.ring_mask);
    ring->tail = acquire(ring->sq_tail);
    ring->submitted_head = acquire(ring->sq_head);
    ring->head = acquire(ring->cq_head);
    return 0;
}

static int probe_operations(struct gb_ring *ring, struct gb_ring_diagnostic *diagnostic)
{
    constexpr unsigned entries = 256;
    size_t bytes = sizeof(struct io_uring_probe) + entries * sizeof(struct io_uring_probe_op);
    struct io_uring_probe *probe = calloc(1, bytes);
    if (!probe)
        return -ENOMEM;
    int result = gb_sys_ring_register(ring->fd, IORING_REGISTER_PROBE, probe, entries);
    static const uint8_t required[] = {
        IORING_OP_NOP,           IORING_OP_READ,    IORING_OP_WRITE,        IORING_OP_POLL_ADD,
        IORING_OP_RECV,          IORING_OP_SEND,    IORING_OP_ASYNC_CANCEL, IORING_OP_RECVMSG,
        IORING_OP_SENDMSG,       IORING_OP_OPENAT2, IORING_OP_STATX,        IORING_OP_MKDIRAT,
        IORING_OP_SOCKET,        IORING_OP_CONNECT, IORING_OP_FSYNC,        IORING_OP_FALLOCATE,
        IORING_OP_READ_MULTISHOT};
    if (result >= 0) {
        for (size_t i = 0; i < sizeof(required); ++i) {
            uint8_t opcode = required[i];
            if (opcode >= probe->ops_len || !(probe->ops[opcode].flags & IO_URING_OP_SUPPORTED)) {
                diagnostic->missing_opcode = opcode;
                result = -EOPNOTSUPP;
                break;
            }
        }
    }
    free_sized(probe, bytes);
    return result;
}

int gb_ring_open(struct gb_ring *ring, const struct gb_ring_config *config,
                 struct gb_ring_diagnostic *diagnostic)
{
    if (!ring || !config || !diagnostic)
        return -EINVAL;
    *ring = (struct gb_ring){.fd = -1, .registered_fd = -1};
    *diagnostic = (struct gb_ring_diagnostic){.stage = GB_RING_PLATFORM};
    int result = platform_check();
    if (result < 0)
        goto fail;
    diagnostic->stage = GB_RING_SETUP;
    if (!config->sq_entries || config->cq_entries < config->sq_entries ||
        (config->work != GB_RING_DEFER && config->work != GB_RING_COOPERATE)) {
        result = -EINVAL;
        goto fail;
    }
    struct io_uring_params params = {.flags = IORING_SETUP_NO_SQARRAY | IORING_SETUP_SINGLE_ISSUER |
                                              IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_CQSIZE |
                                              (config->work == GB_RING_DEFER
                                                   ? IORING_SETUP_DEFER_TASKRUN
                                                   : IORING_SETUP_COOP_TASKRUN),
                                     .cq_entries = config->cq_entries};
    if (config->register_wait)
        params.flags |= IORING_SETUP_R_DISABLED;
    result = gb_sys_ring_setup(config->sq_entries, &params);
    if (result < 0)
        goto fail;
    ring->fd = result;
    ring->features = params.features;
    ring->no_iowait = config->no_iowait;
    diagnostic->stage = GB_RING_FEATURES;
    uint32_t required_features =
        IORING_FEAT_NODROP | IORING_FEAT_SUBMIT_STABLE | IORING_FEAT_EXT_ARG;
    if (config->no_iowait)
        required_features |= IORING_FEAT_NO_IOWAIT;
    diagnostic->missing_features = required_features & ~params.features;
    if (diagnostic->missing_features) {
        result = -EOPNOTSUPP;
        goto fail;
    }
    diagnostic->stage = GB_RING_MAP;
    result = map_ring(ring, &params);
    if (result < 0)
        goto fail;
    diagnostic->stage = GB_RING_PROBE;
    result = probe_operations(ring, diagnostic);
    if (result < 0)
        goto fail;
    if (config->register_wait) {
        diagnostic->stage = GB_RING_WAIT_REGION;
        long page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0) {
            result = -EINVAL;
            goto fail;
        }
        ring->wait_size = (size_t)page_size;
        void *memory = mmap(nullptr, ring->wait_size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
        if (memory == MAP_FAILED) {
            result = -errno;
            goto fail;
        }
        ring->wait_region = memory;
        struct io_uring_region_desc region = {.user_addr = (uintptr_t)memory,
                                              .size = ring->wait_size,
                                              .flags = IORING_MEM_REGION_TYPE_USER};
        struct io_uring_mem_region_reg registration = {.region_uptr = (uintptr_t)&region,
                                                       .flags = IORING_MEM_REGION_REG_WAIT_ARG};
        result = gb_sys_ring_register(ring->fd, IORING_REGISTER_MEM_REGION, &registration, 1);
        if (result < 0)
            goto fail;
    }
    if (config->register_fd) {
        diagnostic->stage = GB_RING_REGISTER_FD;
        struct io_uring_rsrc_update update = {.offset = UINT32_MAX,
                                              .data = (__u64)(unsigned)ring->fd};
        result = gb_sys_ring_register(ring->fd, IORING_REGISTER_RING_FDS, &update, 1);
        if (result != 1) {
            if (result >= 0)
                result = -EPROTO;
            goto fail;
        }
        ring->registered_fd = (int)update.offset;
    }
    if (config->register_wait) {
        diagnostic->stage = GB_RING_ENABLE;
        result = gb_sys_ring_register(ring->fd, IORING_REGISTER_ENABLE_RINGS, nullptr, 0);
        if (result < 0)
            goto fail;
    }
    ring->owner = &owner_cookie;
    diagnostic->stage = GB_RING_READY;
    return 0;
fail:
    diagnostic->error = result;
    (void)unregister_fd(ring);
    if (ring->fd >= 0)
        (void)close(ring->fd);
    unmap_all(ring);
    *ring = (struct gb_ring){.fd = -1, .registered_fd = -1};
    return result;
}

int gb_ring_reserve(struct gb_ring *ring, struct io_uring_sqe **sqe)
{
    int result = owned(ring);
    if (result < 0 || !sqe)
        return result < 0 ? result : -EINVAL;
    *sqe = nullptr;
    /* This transport never enables SQPOLL. With SINGLE_ISSUER and a nonreentrant
     * owner, SQ head can advance only during our enter call. Capture it once at
     * that boundary instead of rereading a shared word for every reserved SQE. */
    if (ring->tail - ring->submitted_head >= ring->sq_entries)
        return -EAGAIN;
    if (ring->live == UINT64_MAX)
        return -EOVERFLOW;
    struct io_uring_sqe *next = &ring->sqes[ring->tail++ & ring->sq_mask];
    *next = (struct io_uring_sqe){};
    ++ring->live;
    uint32_t sq_pending = ring->tail - ring->submitted_head;
    if (sq_pending > ring->sq_high_water)
        ring->sq_high_water = sq_pending;
    if (ring->live > ring->live_high_water)
        ring->live_high_water = ring->live;
    *sqe = next;
    return 0;
}

int gb_ring_enter(struct gb_ring *ring, uint32_t complete, uint64_t deadline_ns)
{
    int result = owned(ring);
    if (result < 0)
        return result;
    if (complete > ring->cq_entries)
        return -EINVAL;
    release(ring->sq_tail, ring->tail);
    uint32_t pending = ring->tail - ring->submitted_head;
    uint32_t flags = IORING_ENTER_GETEVENTS;
    if (ring->registered_fd >= 0)
        flags |= IORING_ENTER_REGISTERED_RING;
    if (ring->no_iowait)
        flags |= IORING_ENTER_NO_IOWAIT;
    void *argument = nullptr;
    size_t size = 0;
    struct __kernel_timespec timeout = {.tv_sec = (int64_t)(deadline_ns / 1'000'000'000),
                                        .tv_nsec = (int64_t)(deadline_ns % 1'000'000'000)};
    struct io_uring_getevents_arg ext = {.ts = (uintptr_t)&timeout};
    if (complete && deadline_ns != UINT64_MAX) {
        flags |= IORING_ENTER_EXT_ARG | IORING_ENTER_ABS_TIMER;
        if (ring->wait_region) {
            *ring->wait_region =
                (struct io_uring_reg_wait){.ts = timeout, .flags = IORING_REG_WAIT_TS};
            flags |= IORING_ENTER_EXT_ARG_REG;
            size = sizeof(*ring->wait_region);
            /* Offset zero into the registered region, not a pointer. */
        } else {
            argument = &ext;
            size = sizeof(ext);
        }
    }
    ++ring->enter_calls;
    result = gb_sys_ring_enter(ring->registered_fd < 0 ? ring->fd : ring->registered_fd, pending,
                               complete, flags, argument, size);
    ring->submitted_head = acquire(ring->sq_head);
    if (result == -EBADR)
        ring->broken = result; /* Kernel reported a dropped completion. */
    return result;
}

int gb_ring_needs_progress(const struct gb_ring *ring)
{
    int result = owned(ring);
    if (result < 0)
        return result;
    if (ring->tail != ring->submitted_head)
        return 1;
    return (acquire(ring->sq_flags) & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)) != 0;
}

int gb_ring_reap(struct gb_ring *ring, struct gb_cqe *events, size_t capacity, size_t *count)
{
    int result = owned(ring);
    if (result < 0 || !count || (capacity && !events))
        return result < 0 ? result : -EINVAL;
    *count = 0;
    if (acquire(ring->sq_dropped))
        return ring->broken = -EPROTO;
    uint32_t available = acquire(ring->cq_tail) - ring->head;
    if (available > ring->cq_entries)
        return ring->broken = -EPROTO;
    if (available > ring->cq_high_water)
        ring->cq_high_water = available;
    size_t n = available < capacity ? available : capacity;
    uint64_t terminals = 0;
    for (size_t i = 0; i < n; ++i) {
        const struct io_uring_cqe *cqe = &ring->cqes[(ring->head + (uint32_t)i) & ring->cq_mask];
        if (cqe->flags & (IORING_CQE_F_32 | IORING_CQE_F_SKIP))
            return ring->broken = -EPROTO;
        events[i] =
            (struct gb_cqe){.token = cqe->user_data, .result = cqe->res, .flags = cqe->flags};
        if (!(cqe->flags & IORING_CQE_F_MORE))
            ++terminals;
    }
    if (terminals > ring->live)
        return ring->broken = -EPROTO;
    ring->live -= terminals;
    ring->head += (uint32_t)n;
    if (n)
        release(ring->cq_head, ring->head);
    ring->overflow_observations = acquire(ring->cq_overflow);
    *count = n;
    return 0;
}

int gb_ring_cancel_all(struct gb_ring *ring, uint64_t timeout_ns)
{
    int result = owned(ring);
    if (result < 0)
        return result;
    if (!timeout_ns || timeout_ns == UINT64_MAX)
        return -EINVAL;
    if (ring->tail != acquire(ring->sq_head))
        return -EBUSY;
    struct io_uring_sync_cancel_reg cancel = {
        .fd = -1,
        .flags = IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL,
        .timeout = {.tv_sec = (int64_t)(timeout_ns / 1'000'000'000),
                    .tv_nsec = (int64_t)(timeout_ns % 1'000'000'000)}};
    return gb_sys_ring_register(ring->fd, IORING_REGISTER_SYNC_CANCEL, &cancel, 1);
}

int gb_ring_close(struct gb_ring *ring)
{
    int result = owned(ring);
    if (result < 0)
        return result;
    if (ring->live || ring->tail != acquire(ring->sq_head) ||
        ring->head != acquire(ring->cq_tail) || (acquire(ring->sq_flags) & IORING_SQ_CQ_OVERFLOW))
        return -EBUSY;
    result = unregister_fd(ring);
    if (result < 0)
        return result;
    /* On Linux even an interrupted close releases the FD: never retry it. */
    int close_result = close(ring->fd);
    int error = close_result < 0 ? -errno : 0;
    unmap_all(ring);
    *ring = (struct gb_ring){.fd = -1, .registered_fd = -1};
    return error;
}
