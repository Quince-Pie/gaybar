#include "reactor/reactor.h"
#include "reactor/reactor_internal.h"
#include "reactor/ring.h"
#include "reactor/syscalls.h"
#include "support.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __real_gb_sys_ring_setup(uint32_t entries, struct io_uring_params *params);
extern int __real_gb_sys_ring_register(int fd, uint32_t opcode, const void *argument,
                                       uint32_t count);
extern int __real_gb_sys_ring_enter(int fd, uint32_t submit, uint32_t complete, uint32_t flags,
                                    const void *argument, size_t size);
extern int __real_gb_sys_monotonic(uint64_t *now_ns);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_mmap(void *address, size_t bytes, int protection, int flags, int fd,
                         off_t offset);
extern void *__real_mremap(void *address, size_t old_bytes, size_t bytes, int flags, ...);
extern int __real_close(int fd);

static thread_local uint32_t reject_registration = UINT32_MAX;
static thread_local bool reject_setup, hide_feature, interrupt_enter, short_enter;
static thread_local unsigned mapping_call, fail_mapping;
static thread_local bool relocate_mremap, close_error, fail_create;
static thread_local bool virtual_clock_active, clock_failure;
static thread_local uint64_t virtual_now;

int __wrap_gb_sys_ring_setup(uint32_t entries, struct io_uring_params *params);
int __wrap_gb_sys_ring_setup(uint32_t entries, struct io_uring_params *params)
{
    if (reject_setup)
        return -EPERM;
    int result = __real_gb_sys_ring_setup(entries, params);
    if (result >= 0 && hide_feature)
        params->features &= ~IORING_FEAT_NO_IOWAIT;
    return result;
}

int __wrap_gb_sys_ring_register(int fd, uint32_t opcode, const void *argument, uint32_t count);
int __wrap_gb_sys_ring_register(int fd, uint32_t opcode, const void *argument, uint32_t count)
{
    if (opcode == reject_registration)
        return -ENOMEM;
    return __real_gb_sys_ring_register(fd, opcode, argument, count);
}

int __wrap_gb_sys_ring_enter(int fd, uint32_t submit, uint32_t complete, uint32_t flags,
                             const void *argument, size_t size);
int __wrap_gb_sys_ring_enter(int fd, uint32_t submit, uint32_t complete, uint32_t flags,
                             const void *argument, size_t size)
{
    if (interrupt_enter) {
        interrupt_enter = false;
        return -EINTR;
    }
    if (short_enter && submit > 1) {
        short_enter = false;
        submit = 1;
    }
    return __real_gb_sys_ring_enter(fd, submit, complete, flags, argument, size);
}

int __wrap_gb_sys_monotonic(uint64_t *now_ns);
int __wrap_gb_sys_monotonic(uint64_t *now_ns)
{
    if (!virtual_clock_active)
        return __real_gb_sys_monotonic(now_ns);
    if (clock_failure)
        return -EIO;
    *now_ns = virtual_now;
    return 0;
}

void *__wrap_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size)
{
    if (fail_create) {
        errno = ENOMEM;
        return nullptr;
    }
    return __real_calloc(count, size);
}

void *__wrap_mmap(void *address, size_t bytes, int protection, int flags, int fd, off_t offset);
void *__wrap_mmap(void *address, size_t bytes, int protection, int flags, int fd, off_t offset)
{
    if (fail_mapping && ++mapping_call == fail_mapping) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(address, bytes, protection, flags, fd, offset);
}

void *__wrap_mremap(void *address, size_t old_bytes, size_t bytes, int flags, ...);
void *__wrap_mremap(void *address, size_t old_bytes, size_t bytes, int flags, ...)
{
    if (fail_mapping && ++mapping_call == fail_mapping) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (!relocate_mremap)
        return __real_mremap(address, old_bytes, bytes, flags);
    void *moved =
        __real_mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(moved != MAP_FAILED && moved != address && bytes >= old_bytes);
    memcpy(moved, address, old_bytes);
    CHECK(munmap(address, old_bytes) == 0);
    return moved;
}

int __wrap_close(int fd);
int __wrap_close(int fd)
{
    int result = __real_close(fd);
    if (!result && close_error) {
        close_error = false;
        errno = EIO;
        return -1;
    }
    return result;
}

static unsigned fd_count(void)
{
    DIR *directory = opendir("/proc/self/fd");
    CHECK(directory != nullptr);
    unsigned count = 0;
    while (readdir(directory))
        ++count;
    CHECK(closedir(directory) == 0);
    return count;
}

/* ---- 1. Raw io_uring ring & fault injection ------------------------------ */

static void open_ring(struct gb_ring *ring, struct gb_ring_config config)
{
    struct gb_ring_diagnostic diagnostic;
    int result = gb_ring_open(ring, &config, &diagnostic);
    if (result)
        fprintf(stderr, "ring setup failed at %s: %d\n", gb_ring_stage_name(diagnostic.stage),
                result);
    CHECK(result == 0);
    CHECK(diagnostic.stage == GB_RING_READY);
}

static struct io_uring_sqe *ring_reserve(struct gb_ring *ring, uint8_t opcode, uint64_t token)
{
    struct io_uring_sqe *sqe;
    CHECK(gb_ring_reserve(ring, &sqe) == 0);
    sqe->opcode = opcode;
    sqe->user_data = token;
    return sqe;
}

static struct gb_cqe receive_one(struct gb_ring *ring)
{
    struct gb_cqe event;
    size_t n;
    uint64_t deadline = test_deadline();
    for (;;) {
        CHECK(gb_ring_reap(ring, &event, 1, &n) == 0);
        if (n)
            return event;
        CHECK(test_now() < deadline);
        int result = gb_ring_enter(ring, 1, deadline);
        CHECK(result >= 0 || result == -EINTR);
    }
}

static void test_ring_configurations(void)
{
    for (unsigned mode = 0; mode < 8; ++mode) {
        struct gb_ring ring;
        struct gb_ring_config config = gb_ring_default_config();
        config.work = (mode & 1) ? GB_RING_COOPERATE : GB_RING_DEFER;
        config.register_fd = (mode & 2) != 0;
        config.register_wait = (mode & 4) != 0;
        open_ring(&ring, config);
        CHECK(ring.sq_entries >= config.sq_entries);
        CHECK(ring.cq_entries >= config.cq_entries);
        CHECK((ring.registered_fd >= 0) == config.register_fd);
        CHECK((ring.wait_region != nullptr) == config.register_wait);
        for (unsigned batch = 0; batch < 16; ++batch) {
            for (unsigned i = 0; i < ring.sq_entries; ++i)
                (void)ring_reserve(&ring, IORING_OP_NOP, (uint64_t)batch * ring.sq_entries + i);
            struct io_uring_sqe *full;
            CHECK(gb_ring_reserve(&ring, &full) == -EAGAIN && full == nullptr);
            CHECK(gb_ring_close(&ring) == -EBUSY);
            CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
            for (unsigned i = 0; i < ring.sq_entries; ++i) {
                struct gb_cqe event = receive_one(&ring);
                CHECK(event.token == (uint64_t)batch * ring.sq_entries + i);
                CHECK(event.result == 0 && event.flags == 0);
            }
            CHECK(ring.live == 0);
        }
        uint64_t before = test_now();
        CHECK(gb_ring_enter(&ring, 1, before + 2'000'000) == -ETIME);
        CHECK(test_now() >= before + 2'000'000);
        CHECK(gb_ring_close(&ring) == 0);
    }
}

static void test_ring_data_cancel_and_overflow(void)
{
    struct gb_ring ring;
    open_ring(&ring, gb_ring_default_config());
    int file = memfd_create("gaybar-ring-test", MFD_CLOEXEC);
    CHECK(file >= 0);
    char text[] = "completion owns the buffer";
    struct io_uring_sqe *sqe = ring_reserve(&ring, IORING_OP_WRITE, 1);
    sqe->fd = file;
    sqe->addr = (uintptr_t)text;
    sqe->len = sizeof(text);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    struct gb_cqe event = receive_one(&ring);
    CHECK(event.token == 1 && event.result == sizeof(text));
    char copied[sizeof(text)] = {};
    sqe = ring_reserve(&ring, IORING_OP_READ, 2);
    sqe->fd = file;
    sqe->addr = (uintptr_t)copied;
    sqe->len = sizeof(copied);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    event = receive_one(&ring);
    CHECK(event.token == 2 && event.result == sizeof(text));
    CHECK(memcmp(text, copied, sizeof(text)) == 0);

    sqe = ring_reserve(&ring, IORING_OP_READ, 3);
    sqe->fd = -1;
    sqe->addr = (uintptr_t)copied;
    sqe->len = sizeof(copied);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    event = receive_one(&ring);
    CHECK(event.token == 3 && event.result == -EBADF);

    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    CHECK(send(sockets[0], text, 5, MSG_NOSIGNAL) == 5);
    sqe = ring_reserve(&ring, IORING_OP_RECV, 4);
    sqe->fd = sockets[1];
    sqe->addr = (uintptr_t)copied;
    sqe->len = sizeof(copied);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    event = receive_one(&ring);
    CHECK(event.token == 4 && event.result == 5 && memcmp(text, copied, 5) == 0);
    CHECK(close(sockets[0]) == 0);
    sqe = ring_reserve(&ring, IORING_OP_RECV, 5);
    sqe->fd = sockets[1];
    sqe->addr = (uintptr_t)copied;
    sqe->len = sizeof(copied);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    event = receive_one(&ring);
    CHECK(event.token == 5 && event.result == 0);
    CHECK(close(sockets[1]) == 0 && close(file) == 0 && gb_ring_close(&ring) == 0);

    open_ring(&ring, gb_ring_default_config());
    int pipefd[2];
    CHECK(pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) == 0);
    sqe = ring_reserve(&ring, IORING_OP_POLL_ADD, 10);
    sqe->fd = pipefd[0];
    sqe->poll32_events = POLLIN;
    sqe->len = IORING_POLL_ADD_MULTI;
    CHECK(gb_ring_enter(&ring, 0, 0) >= 0);
    CHECK(write(pipefd[1], "x", 1) == 1);
    event = receive_one(&ring);
    CHECK(event.token == 10 && (event.result & POLLIN) && (event.flags & IORING_CQE_F_MORE));
    CHECK(ring.live == 1);
    char byte;
    CHECK(read(pipefd[0], &byte, 1) == 1);
    CHECK(gb_ring_close(&ring) == -EBUSY);
    sqe = ring_reserve(&ring, IORING_OP_ASYNC_CANCEL, 11);
    sqe->addr = 10;
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    bool cancel_seen = false, terminal_seen = false;
    while (!cancel_seen || !terminal_seen) {
        event = receive_one(&ring);
        if (event.token == 11) {
            CHECK(!cancel_seen && event.result == 0);
            cancel_seen = true;
        } else {
            CHECK(event.token == 10);
            if (event.flags & IORING_CQE_F_MORE)
                CHECK(event.result & POLLIN);
            else {
                CHECK(!terminal_seen && event.result == -ECANCELED);
                terminal_seen = true;
            }
        }
    }
    CHECK(ring.live == 0);
    sqe = ring_reserve(&ring, IORING_OP_ASYNC_CANCEL, 12);
    sqe->addr = 10;
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) >= 0);
    event = receive_one(&ring);
    CHECK(event.token == 12 && event.result == -ENOENT);

    for (unsigned i = 0; i < 8; ++i) {
        sqe = ring_reserve(&ring, IORING_OP_POLL_ADD, i);
        sqe->fd = pipefd[0];
        sqe->poll32_events = POLLIN;
    }
    CHECK(gb_ring_cancel_all(&ring, 1'000'000) == -EBUSY);
    CHECK(gb_ring_enter(&ring, 0, 0) >= 0);
    CHECK(gb_ring_cancel_all(&ring, 1'000'000'000) >= 0);
    CHECK(gb_ring_close(&ring) == -EBUSY);
    unsigned seen = 0;
    for (unsigned i = 0; i < 8; ++i) {
        event = receive_one(&ring);
        CHECK(event.token < 8 && !(seen & (1U << event.token)));
        CHECK(event.result == -ECANCELED && !(event.flags & IORING_CQE_F_MORE));
        seen |= 1U << event.token;
    }
    CHECK(seen == 255 && ring.live == 0);
    CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0 && gb_ring_close(&ring) == 0);

    struct gb_ring_config small = gb_ring_default_config();
    small.sq_entries = 8;
    small.cq_entries = 8;
    open_ring(&ring, small);
    for (unsigned batch = 0; batch < 4; ++batch) {
        for (unsigned i = 0; i < 8; ++i)
            (void)ring_reserve(&ring, IORING_OP_NOP, batch * 8 + i);
        CHECK(gb_ring_enter(&ring, 0, 0) >= 0);
    }
    CHECK(ring.live == 32);
    uint32_t seen32 = 0;
    for (unsigned i = 0; i < 32; ++i) {
        event = receive_one(&ring);
        CHECK(event.token < 32 && !(seen32 & (1U << event.token)) && event.result == 0);
        seen32 |= 1U << event.token;
    }
    CHECK(seen32 == UINT32_MAX && ring.live == 0 && gb_ring_close(&ring) == 0);
}

static void *foreign_ring_thread(void *pointer)
{
    struct gb_ring *ring = pointer;
    struct io_uring_sqe *sqe;
    struct gb_cqe event;
    size_t n;
    CHECK(gb_ring_reserve(ring, &sqe) == -EXDEV);
    CHECK(gb_ring_enter(ring, 0, 0) == -EXDEV);
    CHECK(gb_ring_reap(ring, &event, 1, &n) == -EXDEV);
    CHECK(gb_ring_cancel_all(ring, 100) == -EXDEV);
    CHECK(gb_ring_close(ring) == -EXDEV);
    return nullptr;
}

static void test_ring_owner_wrap_and_faults(void)
{
    struct gb_ring ring;
    open_ring(&ring, gb_ring_default_config());
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, foreign_ring_thread, &ring) == 0);
    CHECK(pthread_join(thread, nullptr) == 0);

    struct gb_ring model = ring;
    uint32_t sq_head = UINT32_MAX - 1, sq_tail = UINT32_MAX - 1;
    uint32_t cq_head = UINT32_MAX - 1, cq_tail = 2, dropped = 0, overflow = 0;
    struct io_uring_sqe sqes[4] = {};
    struct io_uring_cqe *cqes = calloc(4, sizeof(*cqes));
    CHECK(cqes != nullptr);
    model.sq_head = &sq_head;
    model.sq_tail = &sq_tail;
    model.cq_head = &cq_head;
    model.cq_tail = &cq_tail;
    model.sq_dropped = &dropped;
    model.cq_overflow = &overflow;
    model.sqes = sqes;
    model.cqes = cqes;
    model.sq_entries = model.cq_entries = 4;
    model.sq_mask = model.cq_mask = 3;
    model.tail = model.head = UINT32_MAX - 1;
    model.submitted_head = UINT32_MAX - 1;
    for (unsigned i = 0; i < 4; ++i) {
        struct io_uring_sqe *sqe = ring_reserve(&model, IORING_OP_NOP, i);
        CHECK(sqe == &sqes[(i + 2) % 4]);
        cqes[(i + 2) % 4].user_data = i;
    }
    CHECK(model.tail == 2);
    struct io_uring_sqe *full;
    CHECK(gb_ring_reserve(&model, &full) == -EAGAIN);
    struct gb_cqe events[4];
    size_t n;
    CHECK(gb_ring_reap(&model, events, 4, &n) == 0 && n == 4);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(events[i].token == i);
    CHECK(model.head == 2 && cq_head == 2 && model.live == 0);
    free(cqes);
    CHECK(gb_ring_close(&ring) == 0);

    unsigned before = fd_count();
    struct gb_ring_config config = gb_ring_default_config();
    config.register_wait = true;
    struct gb_ring_diagnostic diagnostic;
    reject_setup = true;
    CHECK(gb_ring_open(&ring, &config, &diagnostic) == -EPERM);
    CHECK(diagnostic.stage == GB_RING_SETUP && ring.fd == -1);
    char msg[256];
    CHECK(gb_ring_format_diagnostic(&diagnostic, msg, sizeof(msg)) > 0);
    CHECK(strstr(msg, "io_uring_setup") != nullptr &&
          strstr(msg, "kernel.io_uring_disabled") != nullptr);
    reject_setup = false;
    hide_feature = true;
    CHECK(gb_ring_open(&ring, &config, &diagnostic) == -EOPNOTSUPP);
    CHECK(diagnostic.stage == GB_RING_FEATURES &&
          diagnostic.missing_features == IORING_FEAT_NO_IOWAIT);
    CHECK(gb_ring_format_diagnostic(&diagnostic, msg, sizeof(msg)) > 0 &&
          strstr(msg, "IORING_FEAT_NO_IOWAIT") != nullptr);
    hide_feature = false;
    struct gb_ring_diagnostic probe_diag = {
        .stage = GB_RING_PROBE,
        .error = -EOPNOTSUPP,
        .missing_opcode = IORING_OP_READ_MULTISHOT,
    };
    CHECK(strcmp(gb_ring_opcode_name(IORING_OP_READ_MULTISHOT), "IORING_OP_READ_MULTISHOT") == 0);
    CHECK(gb_ring_format_diagnostic(&probe_diag, msg, sizeof(msg)) > 0 &&
          strstr(msg, "IORING_OP_READ_MULTISHOT") != nullptr);
    struct gb_ring_diagnostic plat_diag = {.stage = GB_RING_PLATFORM, .error = -ENOSYS};
    CHECK(gb_ring_format_diagnostic(&plat_diag, msg, sizeof(msg)) > 0 &&
          strstr(msg, "Linux 6.18+") != nullptr);
    const struct {
        uint32_t opcode;
        enum gb_ring_stage stage;
    } failures[] = {{IORING_REGISTER_PROBE, GB_RING_PROBE},
                    {IORING_REGISTER_MEM_REGION, GB_RING_WAIT_REGION},
                    {IORING_REGISTER_RING_FDS, GB_RING_REGISTER_FD},
                    {IORING_REGISTER_ENABLE_RINGS, GB_RING_ENABLE}};
    for (unsigned repeat = 0; repeat < 8; ++repeat) {
        for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
            reject_registration = failures[i].opcode;
            CHECK(gb_ring_open(&ring, &config, &diagnostic) == -ENOMEM);
            CHECK(diagnostic.stage == failures[i].stage);
            CHECK(ring.fd == -1 && !ring.owner && !ring.sq_map && fd_count() == before);
        }
    }
    reject_registration = UINT32_MAX;
    CHECK(gb_ring_open(&ring, &config, &diagnostic) == 0);
    CHECK(ring.registered_fd == 0 && gb_ring_close(&ring) == 0 && fd_count() == before);

    config = gb_ring_default_config();
    CHECK(gb_ring_open(&ring, &config, &diagnostic) == 0);
    (void)ring_reserve(&ring, IORING_OP_NOP, 101);
    (void)ring_reserve(&ring, IORING_OP_NOP, 102);
    (void)ring_reserve(&ring, IORING_OP_NOP, 103);
    short_enter = true;
    CHECK(gb_ring_enter(&ring, 0, 0) == 1);
    CHECK(ring.tail - __atomic_load_n(ring.sq_head, __ATOMIC_ACQUIRE) == 2);
    struct gb_cqe short_events[3];
    CHECK(gb_ring_reap(&ring, short_events, 3, &n) == 0 && n == 1);
    CHECK(short_events[0].token == 101 && ring.live == 2);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) == 2);
    CHECK(gb_ring_reap(&ring, short_events, 3, &n) == 0 && n == 2);
    CHECK(short_events[0].token == 102 && short_events[1].token == 103 && ring.live == 0);

    (void)ring_reserve(&ring, IORING_OP_NOP, 104);
    (void)ring_reserve(&ring, IORING_OP_NOP, 105);
    interrupt_enter = true;
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) == -EINTR);
    CHECK(ring.live == 2);
    CHECK(gb_ring_enter(&ring, 1, test_deadline()) == 2);
    CHECK(gb_ring_reap(&ring, short_events, 3, &n) == 0 && n == 2);
    CHECK(short_events[0].token == 104 && short_events[1].token == 105);
    CHECK(ring.sq_high_water == 3 && ring.live_high_water == 3 && ring.cq_high_water >= 2);
    CHECK(ring.live == 0 && gb_ring_close(&ring) == 0);
}

/* ---- 2. Reactor lifecycle, growth, cancellation & mapping faults --------- */

static constexpr uint64_t alice = 101;
static constexpr uint64_t bob = 202;

static struct gb_reactor *create_small_reactor(void)
{
    struct gb_reactor *reactor;
    struct gb_ring_config config = gb_ring_default_config();
    config.sq_entries = 8;
    config.cq_entries = 16;
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    return reactor;
}

static struct gb_reactor *create_default_reactor(void)
{
    struct gb_reactor *reactor;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    return reactor;
}

static struct gb_io_event event_one(struct gb_reactor *reactor)
{
    struct gb_io_event event;
    size_t count;
    uint64_t deadline = test_deadline();
    do {
        CHECK(gb_reactor_poll(reactor, &event, 1, deadline, &count) == 0);
        CHECK(count || test_now() < deadline);
    } while (!count);
    return event;
}

struct history {
    gb_ticket ticket;
    uint64_t owner;
    bool cancel;
    bool terminal;
};

static uint32_t random_word(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *state = x;
}

static void check_history_events(struct gb_reactor *reactor, struct history *history,
                                 size_t created, uint64_t deadline)
{
    struct gb_io_event events[13];
    size_t n;
    CHECK(gb_reactor_poll(reactor, events, 13, deadline, &n) == 0);
    for (size_t i = 0; i < n; ++i) {
        uintptr_t address = (uintptr_t)events[i].context;
        CHECK(address >= (uintptr_t)history && address < (uintptr_t)(history + created));
        CHECK((address - (uintptr_t)history) % sizeof(*history) == 0);
        struct history *entry = events[i].context;
        CHECK(entry->ticket == events[i].ticket && entry->owner == events[i].owner);
        CHECK(!entry->terminal && !(events[i].flags & IORING_CQE_F_MORE));
        if (entry->cancel)
            CHECK(events[i].result == 0 || events[i].result == -ENOENT ||
                  events[i].result == -EALREADY || events[i].result == -ECANCELED);
        else
            CHECK(events[i].result == 0 || events[i].result == -ECANCELED);
        entry->terminal = true;
        CHECK(gb_reactor_retire(reactor, entry->owner, entry->ticket) == 0);
    }
}

static void test_reactor_core(void)
{
    struct gb_reactor *reactor = create_small_reactor();
    enum { count = 1100 };
    gb_ticket tickets[count];
    bool seen[count] = {};
    for (unsigned i = 0; i < count; ++i) {
        CHECK(gb_reactor_nop(reactor, alice, &tickets[i], &tickets[i]) == 0);
        CHECK(gb_reactor_retire(reactor, alice, tickets[i]) == -EBUSY);
    }
    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(reactor, &stats) == 0 && stats.operations == count);
    CHECK(gb_reactor_destroy(&reactor) == -EBUSY && reactor != nullptr);
    unsigned finished = 0;
    while (finished != count) {
        struct gb_io_event events[7];
        size_t received;
        CHECK(gb_reactor_poll(reactor, events, 7, test_deadline(), &received) == 0 && received > 0);
        for (size_t i = 0; i < received; ++i) {
            gb_ticket *context = events[i].context;
            CHECK(context >= tickets && context < tickets + count);
            size_t index = (size_t)(context - tickets);
            CHECK(!seen[index] && events[i].ticket == tickets[index]);
            CHECK(events[i].owner == alice && events[i].result == 0 && events[i].flags == 0);
            seen[index] = true;
            ++finished;
            CHECK(gb_reactor_retire(reactor, bob, events[i].ticket) == -EPERM);
            CHECK(gb_reactor_retire(reactor, alice, events[i].ticket) == 0);
            CHECK(gb_reactor_retire(reactor, alice, events[i].ticket) == -ESTALE);
        }
    }
    CHECK(gb_reactor_get_stats(reactor, &stats) == 0 && stats.operations == 0);
    gb_ticket fresh, ignored;
    CHECK(gb_reactor_nop(reactor, bob, nullptr, &fresh) == 0);
    CHECK(gb_reactor_cancel(reactor, alice, tickets[count - 1], nullptr, &ignored) == -ESTALE);
    struct gb_io_event event = event_one(reactor);
    CHECK(event.ticket == fresh && event.owner == bob && event.result == 0);
    CHECK(gb_reactor_retire(reactor, bob, fresh) == 0);
    CHECK(gb_reactor_destroy(&reactor) == 0 && reactor == nullptr);
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    int file = memfd_create("gaybar-queued-cancel", 0);
    CHECK(file >= 0);
    gb_source source;
    CHECK(gb_reactor_source_adopt(reactor, alice, file, &source) == 0);
    CHECK(fcntl(file, F_GETFD) & FD_CLOEXEC);
    char payload[] = "must never be written";
    gb_ticket wr, cancel, duplicate;
    CHECK(gb_reactor_io(reactor, bob, source, GB_IO_WRITE, payload, sizeof(payload), 0, 0, nullptr,
                        &ignored) == -EPERM);
    CHECK(gb_reactor_io(reactor, alice, source, GB_IO_WRITE, payload, sizeof(payload), 0, 0,
                        nullptr, &wr) == 0);
    CHECK(gb_reactor_cancel(reactor, bob, wr, nullptr, &ignored) == -EPERM);
    CHECK(gb_reactor_cancel(reactor, alice, wr, nullptr, &cancel) == 0);
    CHECK(gb_reactor_cancel(reactor, alice, wr, nullptr, &duplicate) == 0);
    CHECK(gb_reactor_retire(reactor, alice, cancel) == -EBUSY);
    bool target_seen = false, cancel_seen = false, duplicate_seen = false;
    for (unsigned i = 0; i < 3; ++i) {
        event = event_one(reactor);
        if (event.ticket == wr) {
            CHECK(!target_seen && event.result == -ECANCELED);
            target_seen = true;
        } else if (event.ticket == cancel) {
            CHECK(!cancel_seen && event.result == 0);
            cancel_seen = true;
        } else {
            CHECK(event.ticket == duplicate && !duplicate_seen && event.result == -EALREADY);
            duplicate_seen = true;
        }
        CHECK(gb_reactor_retire(reactor, alice, event.ticket) == 0);
    }
    CHECK(target_seen && cancel_seen && duplicate_seen && lseek(file, 0, SEEK_END) == 0);
    CHECK(gb_reactor_source_release(reactor, bob, source) == -EPERM);
    CHECK(gb_reactor_source_release(reactor, alice, source) == 0);
    CHECK(fcntl(file, F_GETFD) == -1 && errno == EBADF);
    int replacement = memfd_create("gaybar-new-source", MFD_CLOEXEC);
    CHECK(replacement >= 0);
    gb_source next_src;
    CHECK(gb_reactor_source_adopt(reactor, bob, replacement, &next_src) == 0);
    CHECK((uint32_t)next_src == (uint32_t)source && next_src != source);
    CHECK(gb_reactor_io(reactor, alice, source, GB_IO_READ, payload, sizeof(payload), 0, 0, nullptr,
                        &ignored) == -ESTALE);
    CHECK(gb_reactor_source_release(reactor, alice, source) == -ESTALE);
    CHECK(gb_reactor_destroy(&reactor) == 0);
    CHECK(fcntl(replacement, F_GETFD) == -1 && errno == EBADF);

    reactor = create_small_reactor();
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    CHECK(gb_reactor_source_adopt(reactor, alice, sockets[0], &source) == 0);
    char data[32] = {};
    gb_ticket rd;
    CHECK(gb_reactor_io(reactor, alice, source, GB_IO_SEND, data, sizeof(data), 0, MSG_ZEROCOPY,
                        data, &ignored) == -EOPNOTSUPP);
    CHECK(gb_reactor_io(reactor, alice, source, GB_IO_RECV, data, sizeof(data), 0, 0, data, &rd) ==
          0);
    CHECK(gb_reactor_flush(reactor) >= 0);
    CHECK(gb_reactor_source_release(reactor, alice, source) == 0);
    CHECK(fcntl(sockets[0], F_GETFD) >= 0);
    CHECK(gb_reactor_io(reactor, alice, source, GB_IO_RECV, data, sizeof(data), 0, 0, data,
                        &ignored) == -ESHUTDOWN);
    CHECK(gb_reactor_cancel(reactor, alice, rd, nullptr, &cancel) == 0);
    target_seen = cancel_seen = false;
    for (unsigned i = 0; i < 2; ++i) {
        event = event_one(reactor);
        if (event.ticket == rd) {
            CHECK(!target_seen && event.result == -ECANCELED && event.context == data);
            target_seen = true;
            CHECK(fcntl(sockets[0], F_GETFD) >= 0);
            CHECK(gb_reactor_retire(reactor, alice, rd) == 0);
            CHECK(fcntl(sockets[0], F_GETFD) == -1 && errno == EBADF);
        } else {
            CHECK(event.ticket == cancel && !cancel_seen && event.result == 0);
            cancel_seen = true;
            CHECK(gb_reactor_retire(reactor, alice, cancel) == 0);
            if (!target_seen)
                CHECK(fcntl(sockets[0], F_GETFD) >= 0);
        }
    }
    CHECK(target_seen && cancel_seen && close(sockets[1]) == 0 &&
          gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    int pipefd[2];
    CHECK(pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) == 0);
    CHECK(gb_reactor_source_duplicate(reactor, alice, pipefd[0], &source) == 0);
    gb_ticket watch;
    CHECK(gb_reactor_watch(reactor, alice, source, POLLIN, true, nullptr, &watch) == 0);
    CHECK(write(pipefd[1], "x", 1) == 1);
    event = event_one(reactor);
    CHECK(event.ticket == watch && (event.result & POLLIN) && (event.flags & IORING_CQE_F_MORE));
    CHECK(gb_reactor_retire(reactor, alice, watch) == -EBUSY);
    char byte;
    CHECK(read(pipefd[0], &byte, 1) == 1);
    CHECK(gb_reactor_cancel(reactor, alice, watch, nullptr, &cancel) == 0);
    bool terminal = false, cancelled = false;
    while (!terminal || !cancelled) {
        event = event_one(reactor);
        if (event.ticket == cancel) {
            CHECK(!cancelled && event.result == 0);
            cancelled = true;
            CHECK(gb_reactor_retire(reactor, alice, cancel) == 0);
        } else {
            CHECK(event.ticket == watch);
            if (event.flags & IORING_CQE_F_MORE)
                CHECK(event.result & POLLIN);
            else {
                CHECK(!terminal && event.result == -ECANCELED);
                terminal = true;
            }
        }
    }
    CHECK(gb_reactor_cancel(reactor, alice, watch, nullptr, &cancel) == 0);
    event = event_one(reactor);
    CHECK(event.ticket == cancel && event.result == -ENOENT);
    CHECK(gb_reactor_retire(reactor, alice, cancel) == 0);
    CHECK(gb_reactor_retire(reactor, alice, watch) == 0);
    CHECK(gb_reactor_source_release(reactor, alice, source) == 0);
    CHECK(fcntl(pipefd[0], F_GETFD) >= 0);
    CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0 && gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    CHECK(pipe2(pipefd, O_CLOEXEC) == 0);
    CHECK(gb_reactor_source_adopt(reactor, bob, pipefd[0], &source) == 0);
    gb_ticket active, queued;
    CHECK(gb_reactor_watch(reactor, bob, source, POLLIN, true, nullptr, &active) == 0);
    CHECK(gb_reactor_flush(reactor) >= 0);
    CHECK(gb_reactor_nop(reactor, alice, nullptr, &queued) == 0);
    CHECK(gb_reactor_stop(reactor) == 0);
    CHECK(gb_reactor_nop(reactor, alice, nullptr, &ignored) == -ESHUTDOWN);
    CHECK(gb_reactor_flush(reactor) >= 0);
    CHECK(gb_reactor_cancel_kernel(reactor, 1'000'000'000) >= 0);
    bool active_seen = false, queued_seen = false;
    for (unsigned i = 0; i < 2; ++i) {
        event = event_one(reactor);
        CHECK(event.result == -ECANCELED);
        if (event.ticket == active) {
            CHECK(!active_seen && event.owner == bob);
            active_seen = true;
        } else {
            CHECK(event.ticket == queued && !queued_seen && event.owner == alice);
            queued_seen = true;
        }
        CHECK(gb_reactor_retire(reactor, event.owner, event.ticket) == 0);
    }
    CHECK(active_seen && queued_seen && gb_reactor_destroy(&reactor) == 0);
    CHECK(fcntl(pipefd[0], F_GETFD) == -1 && errno == EBADF && close(pipefd[1]) == 0);

    reactor = create_small_reactor();
    CHECK(pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) == 0);
    enum { src_count = 140 };
    gb_source sources[src_count];
    gb_ticket watches[src_count];
    bool src_seen[src_count] = {};
    for (unsigned i = 0; i < src_count; ++i) {
        CHECK(gb_reactor_source_duplicate(reactor, alice, pipefd[0], &sources[i]) == 0);
        CHECK(gb_reactor_watch(reactor, alice, sources[i], POLLIN, false, &watches[i],
                               &watches[i]) == 0);
        if (i % 2 == 0)
            CHECK(gb_reactor_source_release(reactor, alice, sources[i]) == 0);
    }
    CHECK(write(pipefd[1], "x", 1) == 1);
    for (unsigned fin = 0; fin < src_count;) {
        struct gb_io_event events[11];
        size_t n;
        CHECK(gb_reactor_poll(reactor, events, 11, test_deadline(), &n) == 0 && n > 0);
        for (size_t i = 0; i < n; ++i) {
            size_t idx = ((uintptr_t)events[i].context - (uintptr_t)watches) / sizeof(*watches);
            CHECK(!src_seen[idx] && events[i].ticket == watches[idx] && events[i].owner == alice);
            CHECK((events[i].result & POLLIN) && !(events[i].flags & IORING_CQE_F_MORE));
            src_seen[idx] = true;
            ++fin;
            CHECK(gb_reactor_retire(reactor, alice, watches[idx]) == 0);
            if (idx % 2 == 0)
                CHECK(gb_reactor_source_release(reactor, alice, sources[idx]) == -ESTALE);
            else
                CHECK(gb_reactor_source_release(reactor, alice, sources[idx]) == 0);
        }
    }
    CHECK(gb_reactor_get_stats(reactor, &stats) == 0 && stats.sources == 0 &&
          stats.operations == 0);
    CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0 && gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    gb_ticket warm;
    CHECK(gb_reactor_nop(reactor, alice, nullptr, &warm) == 0);
    event = event_one(reactor);
    CHECK(event.ticket == warm && gb_reactor_retire(reactor, alice, warm) == 0);
    uint32_t slot_index = reactor->free_slot;
    gb_slot_at(reactor, slot_index)->generation = UINT32_MAX;
    gb_ticket last, next;
    CHECK(gb_reactor_nop(reactor, alice, nullptr, &last) == 0);
    CHECK((uint32_t)last == slot_index && last >> 32 == UINT32_MAX);
    event = event_one(reactor);
    CHECK(event.ticket == last && gb_reactor_retire(reactor, alice, last) == 0);
    CHECK(gb_slot_at(reactor, slot_index)->phase == GB_SLOT_RETIRED);
    CHECK(gb_reactor_nop(reactor, bob, nullptr, &next) == 0 && (uint32_t)next != slot_index);
    CHECK(gb_reactor_cancel(reactor, alice, last, nullptr, &warm) == -ESTALE);
    event = event_one(reactor);
    CHECK(event.ticket == next && event.owner == bob && gb_reactor_retire(reactor, bob, next) == 0);
    int fd = memfd_create("generation-source", MFD_CLOEXEC);
    CHECK(fd >= 0);
    gb_source original;
    CHECK(gb_reactor_source_adopt(reactor, alice, fd, &original) == 0);
    CHECK(gb_reactor_source_release(reactor, alice, original) == 0);
    uint32_t source_index = reactor->free_source;
    reactor->sources[source_index].generation = UINT32_MAX;
    fd = memfd_create("generation-source-last", MFD_CLOEXEC);
    CHECK(fd >= 0);
    gb_source final_source;
    CHECK(gb_reactor_source_adopt(reactor, alice, fd, &final_source) == 0);
    CHECK(final_source >> 32 == UINT32_MAX);
    CHECK(gb_reactor_source_release(reactor, alice, final_source) == 0);
    CHECK(reactor->sources[source_index].phase == GB_SOURCE_RETIRED);
    fd = memfd_create("generation-source-next", MFD_CLOEXEC);
    CHECK(fd >= 0);
    gb_source next_source;
    CHECK(gb_reactor_source_adopt(reactor, bob, fd, &next_source) == 0);
    CHECK((uint32_t)next_source != source_index);
    CHECK(gb_reactor_source_release(reactor, alice, final_source) == -ESTALE);
    CHECK(gb_reactor_source_release(reactor, bob, next_source) == 0);
    CHECK(gb_reactor_destroy(&reactor) == 0);

    for (uint32_t seed = 1; seed <= 2; ++seed) {
        reactor = create_small_reactor();
        enum { attempts = 4000 };
        struct history *history = calloc(attempts, sizeof(*history));
        CHECK(history != nullptr);
        uint32_t random = seed;
        size_t created = 0;
        for (unsigned action = 0; action < attempts; ++action) {
            uint32_t choice = random_word(&random);
            if (created && choice % 4 == 0) {
                check_history_events(reactor, history, created, 0);
            } else if (created && choice % 4 == 1) {
                struct history *target = &history[random_word(&random) % created];
                struct history *entry = &history[created];
                entry->owner = target->owner;
                entry->cancel = true;
                int result = gb_reactor_cancel(reactor, target->owner, target->ticket, entry,
                                               &entry->ticket);
                if (target->terminal)
                    CHECK(result == -ESTALE);
                else {
                    CHECK(result == 0);
                    ++created;
                }
            } else {
                struct history *entry = &history[created];
                *entry = (struct history){.owner = choice & 1 ? alice : bob};
                CHECK(gb_reactor_nop(reactor, entry->owner, entry, &entry->ticket) == 0);
                ++created;
            }
        }
        CHECK(gb_reactor_stop(reactor) == 0);
        CHECK(gb_reactor_get_stats(reactor, &stats) == 0);
        while (stats.operations) {
            check_history_events(reactor, history, created, test_deadline());
            CHECK(gb_reactor_get_stats(reactor, &stats) == 0);
        }
        for (size_t i = 0; i < created; ++i)
            CHECK(history[i].terminal);
        CHECK(gb_reactor_destroy(&reactor) == 0);
        free(history);
    }

    reactor = create_small_reactor();
    uint64_t now = test_now();
    gb_ticket early, late;
    CHECK(gb_reactor_at(reactor, alice, now + 2'000'000, nullptr, &early) == 0);
    CHECK(gb_reactor_at(reactor, alice, now + 50'000'000, nullptr, &late) == 0);
    event = event_one(reactor);
    CHECK(event.ticket == early && event.result == 0 && test_now() >= now + 2'000'000);
    CHECK(gb_reactor_retire(reactor, alice, early) == 0);
    CHECK(gb_reactor_cancel(reactor, alice, late, nullptr, &cancel) == 0);
    bool late_seen = false;
    cancel_seen = false;
    for (unsigned i = 0; i < 2; ++i) {
        event = event_one(reactor);
        if (event.ticket == late) {
            CHECK(!late_seen && event.result == -ECANCELED);
            late_seen = true;
        } else {
            CHECK(event.ticket == cancel && !cancel_seen && event.result == 0);
            cancel_seen = true;
        }
        CHECK(gb_reactor_retire(reactor, alice, event.ticket) == 0);
    }
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    gb_ticket target, first_cancel, second_cancel;
    CHECK(gb_reactor_nop(reactor, alice, nullptr, &target) == 0);
    CHECK(gb_reactor_flush(reactor) >= 0);
    CHECK(gb_reactor_cancel(reactor, alice, target, nullptr, &first_cancel) == 0);
    CHECK(gb_reactor_stop(reactor) == 0);
    CHECK(gb_reactor_cancel(reactor, alice, first_cancel, nullptr, &second_cancel) == 0);
    bool cancel_chain[3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        event = event_one(reactor);
        unsigned index = event.ticket == target ? 0 : event.ticket == first_cancel ? 1 : 2;
        CHECK((index != 2 || event.ticket == second_cancel) && !cancel_chain[index]);
        cancel_chain[index] = true;
        CHECK(event.result == (index == 1 ? -ECANCELED : 0));
        CHECK(gb_reactor_retire(reactor, alice, event.ticket) == 0);
    }
    CHECK(gb_reactor_destroy(&reactor) == 0);
}

static void test_reactor_faults(void)
{
    struct gb_reactor *reactor = (void *)(uintptr_t)1;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    fail_create = true;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == -ENOMEM && reactor == nullptr);
    CHECK(diagnostic.stage == GB_RING_ALLOCATION && diagnostic.error == -ENOMEM);
    fail_create = false;

    reactor = create_default_reactor();
    struct open_how how = {.flags = O_RDONLY | O_CLOEXEC};
    gb_ticket ticket;
    CHECK(gb_reactor_openat2(reactor, 1, 0, "/dev/null", &how, true, nullptr, &ticket) == 0);
    struct gb_io_event event;
    size_t count;
    do {
        CHECK(gb_reactor_poll(reactor, &event, 1, test_deadline(), &count) == 0);
    } while (!count);
    CHECK(event.ticket == ticket && event.result >= 0);
    close_error = true;
    CHECK(gb_reactor_retire(reactor, 1, ticket) == -EIO && fcntl(event.result, F_GETFD) < 0 &&
          errno == EBADF && gb_reactor_retire(reactor, 1, ticket) == -ESTALE &&
          gb_reactor_destroy(&reactor) == 0);

    reactor = create_default_reactor();
    int directory = open("/tmp", O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0);
    gb_source source;
    CHECK(gb_reactor_source_adopt(reactor, 1, directory, &source) == 0);
    mapping_call = 0;
    fail_mapping = 2;
    CHECK(gb_reactor_openat2(reactor, 1, source, "unused", &how, true, nullptr, &ticket) ==
              -ENOMEM &&
          !ticket);
    int transferred;
    CHECK(gb_reactor_source_take(reactor, 1, source, &transferred) == 0 &&
          transferred == directory && close(transferred) == 0);
    fail_mapping = 0;
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_default_reactor();
    mapping_call = 0;
    fail_mapping = 2;
    ticket = 99;
    CHECK(gb_reactor_nop(reactor, 1, nullptr, &ticket) == -ENOMEM && ticket == 0);
    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(reactor, &stats) == 0 && stats.operations == 0);
    CHECK(reactor->metadata_map_bytes > 0 && reactor->payload_map_bytes == 0);
    CHECK(reactor->operation_capacity == 0 && reactor->unused_slot == 0);
    fail_mapping = 0;
    CHECK(gb_reactor_nop(reactor, 1, nullptr, &ticket) == 0);
    CHECK(gb_reactor_poll(reactor, &event, 1, test_deadline(), &count) == 0 && count == 1);
    CHECK(event.ticket == ticket && event.result == 0);
    CHECK(gb_reactor_retire(reactor, 1, ticket) == 0 && gb_reactor_destroy(&reactor) == 0);

    reactor = create_default_reactor();
    mapping_call = 0;
    fail_mapping = 2;
    CHECK(gb_reactor_nop(reactor, 1, nullptr, &ticket) == -ENOMEM);
    fail_mapping = 0;
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_default_reactor();
    int fd = memfd_create("gaybar-partial-growth", MFD_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(gb_reactor_source_adopt(reactor, 1, fd, &source) == 0);
    char payload[] = "cancel before publication";
    gb_ticket tickets[129];
    CHECK(gb_reactor_io(reactor, 1, source, GB_IO_WRITE, payload, sizeof(payload), 0, 0,
                        &tickets[0], &tickets[0]) == 0);
    for (unsigned i = 1; i < 128; ++i)
        CHECK(gb_reactor_nop(reactor, 1, &tickets[i], &tickets[i]) == 0);
    CHECK(reactor->operation_capacity == 128);
    uintptr_t old_metadata = (uintptr_t)reactor->slots;
    mapping_call = 0;
    fail_mapping = 2;
    relocate_mremap = true;
    CHECK(gb_reactor_cancel(reactor, 1, tickets[0], &tickets[128], &tickets[128]) == -ENOMEM);
    CHECK(tickets[128] == 0 && reactor->operation_count == 128 &&
          reactor->operation_capacity == 128);
    CHECK((uintptr_t)reactor->slots != old_metadata);
    fail_mapping = 0;
    CHECK(gb_reactor_cancel(reactor, 1, tickets[0], &tickets[128], &tickets[128]) == 0);
    bool seen[129] = {};
    unsigned total = 0;
    while (total < 129) {
        struct gb_io_event events[17];
        CHECK(gb_reactor_poll(reactor, events, 17, test_deadline(), &count) == 0 && count > 0);
        for (size_t i = 0; i < count; ++i) {
            size_t index = ((uintptr_t)events[i].context - (uintptr_t)tickets) / sizeof(*tickets);
            CHECK(!seen[index] && events[i].ticket == tickets[index] && events[i].owner == 1);
            CHECK(events[i].result == (index == 0 ? -ECANCELED : 0));
            seen[index] = true;
            ++total;
            CHECK(gb_reactor_retire(reactor, 1, events[i].ticket) == 0);
        }
    }
    CHECK(lseek(fd, 0, SEEK_END) == 0 && gb_reactor_destroy(&reactor) == 0);
    relocate_mremap = false;

    reactor = create_default_reactor();
    fd = memfd_create("gaybar-source-allocation", 0);
    CHECK(fd >= 0);
    mapping_call = 0;
    fail_mapping = 1;
    CHECK(gb_reactor_source_adopt(reactor, 1, fd, &source) == -ENOMEM && source == 0);
    CHECK(fcntl(fd, F_GETFD) == 0);
    fail_mapping = 0;
    CHECK(gb_reactor_source_adopt(reactor, 1, fd, &source) == 0);
    close_error = true;
    CHECK(gb_reactor_destroy(&reactor) == -EIO && reactor == nullptr);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF && gb_reactor_destroy(&reactor) == 0);

    for (unsigned fail = 1; fail <= 3; ++fail) {
        reactor = create_default_reactor();
        mapping_call = 0;
        fail_mapping = fail;
        gb_ticket timer = 99;
        CHECK(gb_reactor_at(reactor, 1, UINT64_MAX, nullptr, &timer) == -ENOMEM && timer == 0);
        CHECK(gb_reactor_get_stats(reactor, &stats) == 0 && stats.operations == 0 &&
              stats.timers == 0);
        uint64_t when;
        CHECK(gb_reactor_next_deadline(reactor, &when) == 0);
        fail_mapping = 0;
        CHECK(gb_reactor_at(reactor, 1, UINT64_MAX, nullptr, &timer) == 0);
        CHECK(gb_reactor_next_deadline(reactor, &when) == 1 && when == UINT64_MAX);
        gb_ticket cancel;
        CHECK(gb_reactor_cancel(reactor, 1, timer, nullptr, &cancel) == 0);
        struct gb_io_event events[2];
        CHECK(gb_reactor_poll(reactor, events, 2, test_deadline(), &count) == 0 && count == 2);
        for (size_t i = 0; i < count; ++i) {
            CHECK(events[i].ticket == timer || events[i].ticket == cancel);
            CHECK(events[i].result == (events[i].ticket == timer ? -ECANCELED : 0));
            CHECK(gb_reactor_retire(reactor, 1, events[i].ticket) == 0);
        }
        CHECK(gb_reactor_destroy(&reactor) == 0);
    }
}

/* ---- 3. 4-ary heap deadlines & virtual clock ----------------------------- */

static struct gb_io_event next_timer_event(struct gb_reactor *reactor)
{
    struct gb_io_event event;
    size_t count;
    CHECK(gb_reactor_poll(reactor, &event, 1, 0, &count) == 0 && count == 1);
    return event;
}

struct oracle {
    gb_ticket ticket;
    uint64_t deadline;
    uint64_t owner;
    bool control, scheduled, cancelled, delivered;
};

static void consume_timers(struct gb_reactor *reactor, struct oracle *records, size_t count)
{
    (void)records;
    (void)count;
    struct gb_io_event events[17];
    size_t n;
    CHECK(gb_reactor_poll(reactor, events, 17, 0, &n) == 0);
    for (size_t i = 0; i < n; ++i) {
        struct oracle *entry = events[i].context;
        CHECK(!entry->delivered && entry->ticket == events[i].ticket &&
              entry->owner == events[i].owner && events[i].flags == 0);
        CHECK(events[i].result == (entry->cancelled ? -ECANCELED : 0));
        if (!entry->control && !entry->cancelled)
            CHECK(entry->deadline <= virtual_now);
        entry->delivered = true;
        entry->scheduled = false;
        CHECK(gb_reactor_retire(reactor, entry->owner, entry->ticket) == 0);
    }
}

static void validate_heap(struct gb_reactor *reactor, const struct oracle *records, size_t count)
{
    uint64_t minimum = UINT64_MAX;
    size_t expected = 0;
    for (size_t i = 0; i < count; ++i)
        if (records[i].scheduled) {
            ++expected;
            if (records[i].deadline < minimum)
                minimum = records[i].deadline;
        }
    uint64_t actual;
    CHECK(gb_reactor_next_deadline(reactor, &actual) == (expected ? 1 : 0));
    CHECK(!expected || actual == minimum);
    CHECK(reactor->deadline_count == expected);
    size_t slots = reactor->unused_slot;
    bool *seen = calloc(slots ? slots : 1, sizeof(*seen));
    CHECK(seen != nullptr);
    uint32_t padding = GB_DEADLINE_ARITY - 1;
    for (uint32_t i = 0; i < reactor->deadline_count; ++i) {
        struct gb_deadline_entry entry = reactor->deadline_entries[(size_t)i + padding];
        CHECK(entry.slot < slots && !seen[entry.slot]);
        CHECK(gb_slot_at(reactor, entry.slot)->phase == GB_SLOT_TIMER);
        seen[entry.slot] = true;
        CHECK(payload_at(reactor, entry.slot)->timer_position == i);
        if (i)
            CHECK(reactor->deadline_entries[(i - 1) / GB_DEADLINE_ARITY + padding].when <=
                  entry.when);
    }
    for (size_t i = 0; i < count; ++i)
        if (records[i].scheduled)
            CHECK(seen[(uint32_t)records[i].ticket]);
    free(seen);
}

static void test_timers(void)
{
    virtual_clock_active = true;
    clock_failure = false;
    virtual_now = 0;

    struct gb_reactor *reactor = create_small_reactor();
    gb_ticket first, second, last;
    CHECK(gb_reactor_at(reactor, 1, 10, nullptr, &first) == 0);
    CHECK(gb_reactor_at(reactor, 2, 20, nullptr, &second) == 0);
    CHECK(gb_reactor_at(reactor, 1, UINT64_MAX, nullptr, &last) == 0);
    uint64_t deadline;
    CHECK(gb_reactor_next_deadline(reactor, &deadline) == 1 && deadline == 10);
    struct gb_io_event event;
    size_t count;
    virtual_now = 9;
    CHECK(gb_reactor_poll(reactor, &event, 1, 0, &count) == 0 && count == 0);
    CHECK(gb_reactor_reschedule(reactor, 2, first, 0) == -EPERM);
    CHECK(gb_reactor_reschedule(reactor, 1, first, 30) == 0);
    CHECK(gb_reactor_next_deadline(reactor, &deadline) == 1 && deadline == 20);
    CHECK(gb_reactor_reschedule(reactor, 1, first, 5) == 0);
    event = next_timer_event(reactor);
    CHECK(event.ticket == first && event.owner == 1 && event.result == 0);
    CHECK(gb_reactor_reschedule(reactor, 1, first, 40) == -EALREADY);
    CHECK(gb_reactor_retire(reactor, 1, first) == 0);
    gb_ticket cancel;
    CHECK(gb_reactor_cancel(reactor, 1, second, nullptr, &cancel) == -EPERM);
    CHECK(gb_reactor_cancel(reactor, 2, second, nullptr, &cancel) == 0);
    bool target_seen = false, cancel_seen = false;
    for (unsigned i = 0; i < 2; ++i) {
        event = next_timer_event(reactor);
        if (event.ticket == second) {
            CHECK(!target_seen && event.result == -ECANCELED);
            target_seen = true;
        } else {
            CHECK(event.ticket == cancel && !cancel_seen && event.result == 0);
            cancel_seen = true;
        }
        CHECK(gb_reactor_retire(reactor, 2, event.ticket) == 0);
    }
    CHECK(gb_reactor_next_deadline(reactor, &deadline) == 1 && deadline == UINT64_MAX);
    virtual_now = UINT64_MAX - 1;
    CHECK(gb_reactor_poll(reactor, &event, 1, 0, &count) == 0 && count == 0);
    virtual_now = UINT64_MAX;
    event = next_timer_event(reactor);
    CHECK(event.ticket == last && event.result == 0 && gb_reactor_retire(reactor, 1, last) == 0);
    CHECK(gb_reactor_next_deadline(reactor, &deadline) == 0);
    CHECK(gb_reactor_reschedule(reactor, 1, first, 1) == -ESTALE);
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    virtual_now = 0;
    gb_ticket timer, nop;
    CHECK(gb_reactor_at(reactor, 1, 10, nullptr, &timer) == 0);
    CHECK(gb_reactor_nop(reactor, 2, nullptr, &nop) == 0);
    CHECK(gb_reactor_flush(reactor) >= 0);
    clock_failure = true;
    CHECK(gb_reactor_poll(reactor, &event, 1, 0, &count) == -EIO && count == 1);
    CHECK(event.ticket == nop && event.result == 0 && gb_reactor_retire(reactor, 2, nop) == 0);
    CHECK(gb_reactor_next_deadline(reactor, &deadline) == 1 && deadline == 10);
    clock_failure = false;
    virtual_now = 10;
    CHECK(gb_reactor_nop(reactor, 2, nullptr, &nop) == 0 && gb_reactor_flush(reactor) >= 0);
    reactor->kernel_first = true;
    event = next_timer_event(reactor);
    CHECK(event.ticket == nop && gb_reactor_retire(reactor, 2, nop) == 0);
    CHECK(gb_reactor_reschedule(reactor, 1, timer, 100) == -EALREADY);
    CHECK(gb_reactor_retire(reactor, 1, timer) == -EBUSY);
    event = next_timer_event(reactor);
    CHECK(event.ticket == timer && event.result == 0 && gb_reactor_retire(reactor, 1, timer) == 0);
    CHECK(gb_reactor_destroy(&reactor) == 0);

    reactor = create_small_reactor();
    virtual_now = 0;
    gb_ticket ignored;
    for (unsigned i = 0; i < 100; ++i)
        CHECK(gb_reactor_at(reactor, 1, 0, nullptr, &ignored) == 0);
    unsigned timers = 0, io = 0;
    for (unsigned i = 0; i < 12; ++i) {
        CHECK(gb_reactor_nop(reactor, 2, nullptr, &ignored) == 0 && gb_reactor_flush(reactor) >= 0);
        event = next_timer_event(reactor);
        if (event.owner == 1)
            ++timers;
        else {
            CHECK(event.owner == 2);
            ++io;
        }
        CHECK(gb_reactor_retire(reactor, event.owner, event.ticket) == 0);
        if (i == 1)
            CHECK(timers && io);
    }
    CHECK(timers >= 5 && io >= 5);
    gb_ticket future;
    CHECK(gb_reactor_at(reactor, 1, UINT64_MAX, nullptr, &future) == 0);
    CHECK(gb_reactor_stop(reactor) == 0);
    CHECK(gb_reactor_reschedule(reactor, 1, future, 0) == -ESHUTDOWN);
    CHECK(gb_reactor_at(reactor, 1, 1, nullptr, &ignored) == -ESHUTDOWN);
    struct gb_reactor_stats stats;
    CHECK(gb_reactor_get_stats(reactor, &stats) == 0);
    while (stats.operations) {
        event = next_timer_event(reactor);
        CHECK(gb_reactor_retire(reactor, event.owner, event.ticket) == 0);
        CHECK(gb_reactor_get_stats(reactor, &stats) == 0);
    }
    CHECK(gb_reactor_destroy(&reactor) == 0);

    for (uint32_t seed = 1; seed <= 2; ++seed) {
        reactor = create_small_reactor();
        enum { actions = 2000 };
        struct oracle *records = calloc(actions, sizeof(*records));
        CHECK(records != nullptr);
        size_t nrec = 0;
        uint32_t random = seed;
        virtual_now = 0;
        for (unsigned action = 0; action < actions; ++action) {
            uint32_t choice = random_word(&random);
            uint64_t when =
                seed == 1 ? 1 : ((uint64_t)random_word(&random) << 32) | random_word(&random);
            if (!when)
                when = 1;
            if (!nrec || choice % 3 == 0) {
                struct oracle *entry = &records[nrec];
                *entry = (struct oracle){
                    .owner = choice & 1 ? 1 : 2, .deadline = when, .scheduled = true};
                CHECK(gb_reactor_at(reactor, entry->owner, when, entry, &entry->ticket) == 0);
                ++nrec;
            } else {
                struct oracle *entry = &records[random_word(&random) % nrec];
                if (entry->scheduled && choice % 3 == 1) {
                    CHECK(gb_reactor_reschedule(reactor, entry->owner, entry->ticket, when) == 0);
                    entry->deadline = when;
                } else if (entry->scheduled) {
                    struct oracle *control = &records[nrec];
                    *control = (struct oracle){.owner = entry->owner, .control = true};
                    CHECK(gb_reactor_cancel(reactor, entry->owner, entry->ticket, control,
                                            &control->ticket) == 0);
                    ++nrec;
                    entry->scheduled = false;
                    entry->cancelled = true;
                }
            }
            if (action % 7 == 0)
                consume_timers(reactor, records, nrec);
            validate_heap(reactor, records, nrec);
        }
        virtual_now = UINT64_MAX;
        do {
            consume_timers(reactor, records, nrec);
            CHECK(gb_reactor_get_stats(reactor, &stats) == 0);
        } while (stats.operations);
        for (size_t i = 0; i < nrec; ++i)
            CHECK(records[i].delivered);
        CHECK(gb_reactor_destroy(&reactor) == 0);
        free(records);
    }

    virtual_clock_active = false;
}

/* ---- 4. Filesystem & socket operations (incl. fd 0) ---------------------- */

static void run_filesystem(bool zero)
{
    unsigned before = fd_count();
    mode_t previous_mask = umask(077);
    char path[] = "/tmp/gaybar-filesystem-XXXXXX";
    CHECK(mkdtemp(path));
    int root = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    struct gb_reactor *r = create_default_reactor();
    gb_source directory;
    CHECK(gb_reactor_source_adopt(r, 11, root, &directory) == 0);
    struct open_how how = {.flags = O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC,
                           .mode = 0600,
                           .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS};
    gb_ticket ticket = 999;
    struct open_how unsafe = {.flags = O_RDONLY};
    CHECK(gb_reactor_openat2(r, 11, directory, "file", &unsafe, false, nullptr, &ticket) ==
              -EINVAL &&
          !ticket);
    CHECK(gb_reactor_openat2(r, 12, directory, "file", &how, false, nullptr, &ticket) == -EPERM &&
          !ticket);
    CHECK(gb_reactor_openat2(r, 11, 0, "file", &how, false, nullptr, &ticket) == -EINVAL &&
          !ticket);
    if (zero)
        CHECK(close(STDIN_FILENO) == 0);
    CHECK(gb_reactor_openat2(r, 11, directory, "file", &how, true, &how, &ticket) == 0);
    int fd = 999;
    CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == -EBUSY && fd == 999);
    struct gb_io_event event = event_one(r);
    CHECK(event.ticket == ticket && event.owner == 11 && event.context == &how &&
          event.result >= 0);
    CHECK(gb_reactor_take_descriptor(r, 12, ticket, &fd) == -EPERM && fd == 999);
    CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == 0 && fd == event.result &&
          (!zero || fd == 0));
    int held = fd;
    CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == -ENODATA && fd == held);
    CHECK(gb_reactor_retire(r, 11, ticket) == 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) &&
          write(fd, "data", 4) == 4);
    CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == -ESTALE);
    gb_source file;
    CHECK(gb_reactor_source_adopt(r, 11, held, &file) == 0);
    CHECK(gb_reactor_sync(r, 12, file, true, nullptr, &ticket) == -EPERM && !ticket);
    CHECK(gb_reactor_io(r, 11, file, GB_IO_FSYNC, nullptr, 0, 0, UINT32_MAX, nullptr, &ticket) ==
              -EINVAL &&
          !ticket);
    for (unsigned mode = 0; mode < 2; ++mode) {
        CHECK(!gb_reactor_sync(r, 11, file, mode != 0, &mode, &ticket));
        event = event_one(r);
        CHECK(event.ticket == ticket && event.owner == 11 && event.context == &mode &&
              !event.result && !gb_reactor_retire(r, 11, ticket));
    }
    CHECK(gb_reactor_punch(r, 11, file, INT64_MAX, 1, nullptr, &ticket) == -EINVAL && !ticket &&
          gb_reactor_punch(r, 12, file, 1, 2, nullptr, &ticket) == -EPERM && !ticket);
    CHECK(!gb_reactor_punch(r, 11, file, 1, 2, nullptr, &ticket));
    event = event_one(r);
    char punched[4];
    CHECK(event.ticket == ticket && !event.result && !gb_reactor_retire(r, 11, ticket) &&
          pread(held, punched, sizeof(punched), 0) == 4 && !memcmp(punched, "d\0\0a", 4));
    struct statx metadata = {};
    CHECK(gb_reactor_statx(r, 11, file, "", AT_EMPTY_PATH, STATX_TYPE, &metadata, nullptr,
                           &ticket) == 0 &&
          gb_reactor_source_take(r, 11, file, &fd) == -EBUSY);
    int borrowed = -1;
    CHECK(gb_reactor_source_borrow(r, 12, file, &borrowed) == -EPERM && borrowed == -1 &&
          !gb_reactor_source_borrow(r, 11, file, &borrowed) && borrowed == held);
    event = event_one(r);
    CHECK(!event.result && gb_reactor_source_take(r, 11, file, &fd) == -EBUSY &&
          gb_reactor_retire(r, 11, ticket) == 0 &&
          gb_reactor_source_take(r, 12, file, &fd) == -EPERM &&
          gb_reactor_source_take(r, 11, file, &fd) == 0 && fd == held &&
          gb_reactor_source_borrow(r, 11, file, &borrowed) == -ESTALE &&
          gb_reactor_source_release(r, 11, file) == -ESTALE &&
          gb_reactor_source_adopt(r, 11, held, &file) == 0);
    CHECK(gb_reactor_statx(r, 11, file, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &metadata, &metadata,
                           &ticket) == 0);
    CHECK(gb_reactor_source_release(r, 11, file) == 0 && fcntl(held, F_GETFD) >= 0);
    CHECK(gb_reactor_source_take(r, 11, file, &fd) == -ESHUTDOWN);
    CHECK(gb_reactor_source_borrow(r, 11, file, &borrowed) == -ESHUTDOWN);
    event = event_one(r);
    CHECK(event.ticket == ticket && !event.result && event.context == &metadata &&
          (metadata.stx_mask & (STATX_TYPE | STATX_MODE | STATX_UID | STATX_SIZE)) ==
              (STATX_TYPE | STATX_MODE | STATX_UID | STATX_SIZE) &&
          S_ISREG(metadata.stx_mode) && (metadata.stx_mode & 0777) == 0600 &&
          metadata.stx_uid == geteuid() && metadata.stx_size == 4);
    CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == -EINVAL &&
          gb_reactor_retire(r, 11, ticket) == 0 && fcntl(held, F_GETFD) < 0 && errno == EBADF);
    if (zero)
        CHECK(open("/dev/null", O_RDONLY | O_CLOEXEC) == STDIN_FILENO);
    how = (struct open_how){.flags = O_RDONLY | O_CLOEXEC, .resolve = RESOLVE_BENEATH};
    CHECK(gb_reactor_openat2(r, 11, directory, "file", &how, false, nullptr, &ticket) == 0);
    event = event_one(r);
    CHECK(event.ticket == ticket && event.result >= 0);
    held = event.result;
    gb_ticket cancel;
    CHECK(gb_reactor_cancel(r, 11, ticket, nullptr, &cancel) == 0);
    struct gb_io_event canceled = event_one(r);
    CHECK(canceled.ticket == cancel && canceled.result == -ENOENT && fcntl(held, F_GETFD) >= 0);
    CHECK(gb_reactor_retire(r, 11, cancel) == 0 && gb_reactor_retire(r, 11, ticket) == 0 &&
          fcntl(held, F_GETFD) < 0 && errno == EBADF);
    how.flags |= O_CREAT | O_EXCL;
    how.mode = 0600;
    CHECK(gb_reactor_openat2(r, 11, directory, "canceled", &how, true, nullptr, &ticket) == 0 &&
          gb_reactor_cancel(r, 11, ticket, nullptr, &cancel) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        event = event_one(r);
        CHECK(event.ticket == ticket || event.ticket == cancel);
        CHECK(event.result == (event.ticket == ticket ? -ECANCELED : 0));
        if (event.ticket == ticket)
            CHECK(gb_reactor_take_descriptor(r, 11, ticket, &fd) == -ENODATA);
        CHECK(gb_reactor_retire(r, 11, event.ticket) == 0);
    }
    CHECK(faccessat(root, "canceled", F_OK, 0) < 0 && errno == ENOENT);
    CHECK(symlinkat("/etc/passwd", root, "escape") == 0);
    how = (struct open_how){.flags = O_RDONLY | O_CLOEXEC, .resolve = RESOLVE_BENEATH};
    CHECK(gb_reactor_openat2(r, 11, directory, "escape", &how, false, nullptr, &ticket) == 0);
    event = event_one(r);
    CHECK(event.result == -EXDEV && gb_reactor_take_descriptor(r, 11, ticket, &fd) == -ENODATA &&
          gb_reactor_retire(r, 11, ticket) == 0);
    CHECK(gb_reactor_statx(r, 11, directory, "escape", AT_SYMLINK_NOFOLLOW, STATX_TYPE, &metadata,
                           nullptr, &ticket) == 0);
    event = event_one(r);
    CHECK(!event.result && S_ISLNK(metadata.stx_mode) && gb_reactor_retire(r, 11, ticket) == 0);
    CHECK(gb_reactor_mkdirat(r, 11, directory, "private", 0700, nullptr, &ticket) == 0);
    event = event_one(r);
    CHECK(!event.result && gb_reactor_retire(r, 11, ticket) == 0);
    how = (struct open_how){.flags = O_PATH | O_DIRECTORY | O_CLOEXEC, .resolve = RESOLVE_BENEATH};
    CHECK(gb_reactor_openat2(r, 11, directory, "private", &how, false, nullptr, &ticket) == 0);
    event = event_one(r);
    CHECK(event.result >= 0 && gb_reactor_take_descriptor(r, 11, ticket, &fd) == 0 &&
          gb_reactor_retire(r, 11, ticket) == 0 && close(fd) == 0);
    CHECK(unlinkat(root, "private", AT_REMOVEDIR) == 0 && unlinkat(root, "escape", 0) == 0 &&
          unlinkat(root, "file", 0) == 0);
    how.resolve = 0;
    CHECK(gb_reactor_openat2(r, 11, 0, path, &how, true, nullptr, &ticket) == 0);
    CHECK(gb_reactor_source_release(r, 11, directory) == 0 && fcntl(root, F_GETFD) < 0 &&
          errno == EBADF);
    event = event_one(r);
    CHECK(event.result >= 0 && gb_reactor_retire(r, 11, ticket) == 0);
    CHECK(gb_reactor_stop(r) == 0 &&
          gb_reactor_openat2(r, 11, 0, path, &how, false, nullptr, &ticket) == -ESHUTDOWN &&
          !ticket && gb_reactor_destroy(&r) == 0 && rmdir(path) == 0);
    umask(previous_mask);
    CHECK(fd_count() == before);
}

static void run_socket(bool zero)
{
    unsigned before = fd_count();
    struct gb_reactor *r = create_default_reactor();
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(server >= 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "gb-socket-%ld-%d",
                   (long)getpid(), zero) > 0 &&
          bind(server, (struct sockaddr *)&address, sizeof(address)) == 0 &&
          listen(server, 8) == 0);
    gb_ticket ticket = 999;
    CHECK(gb_reactor_socket(r, 9, AF_UNIX, SOCK_STREAM, 0, nullptr, &ticket) == -EINVAL && !ticket);
    if (zero)
        CHECK(close(STDIN_FILENO) == 0);
    CHECK(gb_reactor_socket(r, 9, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, &address, &ticket) == 0);
    int fd = 999;
    CHECK(gb_reactor_take_descriptor(r, 9, ticket, &fd) == -EBUSY && fd == 999);
    struct gb_io_event event = event_one(r);
    CHECK(event.result >= 0 && event.ticket == ticket && event.context == &address &&
          (!zero || event.result == 0));
    CHECK(gb_reactor_take_descriptor(r, 10, ticket, &fd) == -EPERM && fd == 999 &&
          gb_reactor_take_descriptor(r, 9, ticket, &fd) == 0 && fd == event.result &&
          (fcntl(fd, F_GETFD) & FD_CLOEXEC) &&
          gb_reactor_take_descriptor(r, 9, ticket, &fd) == -ENODATA &&
          gb_reactor_retire(r, 9, ticket) == 0);
    gb_source source;
    CHECK(gb_reactor_source_adopt(r, 9, fd, &source) == 0);
    CHECK(gb_reactor_connect(r, 10, source, (struct sockaddr *)&address, sizeof(address), nullptr,
                             &ticket) == -EPERM &&
          !ticket);
    CHECK(gb_reactor_connect(r, 9, source, (struct sockaddr *)&address, UINT32_MAX, nullptr,
                             &ticket) == -EINVAL &&
          !ticket);
    CHECK(gb_reactor_connect(r, 9, source, (struct sockaddr *)&address, sizeof(address), &address,
                             &ticket) == 0 &&
          gb_reactor_source_release(r, 9, source) == 0 && fcntl(fd, F_GETFD) >= 0);
    event = event_one(r);
    CHECK(!event.result && event.context == &address && gb_reactor_retire(r, 9, ticket) == 0 &&
          fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    if (zero)
        CHECK(open("/dev/null", O_RDONLY | O_CLOEXEC) == STDIN_FILENO);
    for (unsigned i = 0; i < 32; ++i) {
        CHECK(gb_reactor_socket(r, 9, AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0, nullptr, &ticket) ==
              0);
        if (i & 1)
            CHECK(gb_reactor_flush(r) >= 0);
        gb_ticket cancel;
        CHECK(gb_reactor_cancel(r, 9, ticket, nullptr, &cancel) == 0);
        for (unsigned j = 0; j < 2; ++j) {
            event = event_one(r);
            CHECK(event.ticket == cancel || event.ticket == ticket);
            if (event.ticket == ticket) {
                CHECK(event.result >= 0 || event.result == -ECANCELED || event.result == -EINTR);
                int created = event.result;
                if (created >= 0)
                    CHECK(fcntl(created, F_GETFD) & FD_CLOEXEC);
                CHECK(gb_reactor_retire(r, 9, event.ticket) == 0);
                if (created >= 0)
                    CHECK(fcntl(created, F_GETFD) < 0 && errno == EBADF);
            } else {
                CHECK(event.result == 0 || event.result == -ENOENT || event.result == -EALREADY);
                CHECK(gb_reactor_retire(r, 9, event.ticket) == 0);
            }
        }
    }
    CHECK(close(server) == 0 && gb_reactor_stop(r) == 0 &&
          gb_reactor_socket(r, 9, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, nullptr, &ticket) ==
              -ESHUTDOWN &&
          gb_reactor_destroy(&r) == 0 && fd_count() == before);
}

static void test_filesystem_and_socket(void)
{
    run_filesystem(false);
    run_socket(false);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        run_filesystem(true);
        run_socket(true);
        _Exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    test_ring_configurations();
    test_ring_data_cancel_and_overflow();
    test_ring_owner_wrap_and_faults();
    test_reactor_core();
    test_reactor_faults();
    test_timers();
    test_filesystem_and_socket();
    puts("reactor_suite: ring, split-plane reactor, 4-ary deadlines, filesystem & sockets passed");
}
