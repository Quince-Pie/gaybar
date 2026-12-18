#include "broker/configured_internal.h"
#include "broker/files.h"
#include "broker/scopes_internal.h"
#include "broker/service.h"
#include "config/prepared.h"
#include "protocol/clock.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "support.h"
#include "system/address_space.h"
#include "system/clock.h"
#include "system/epoch.h"
#include "worker/wire.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* ========================================================================== *
 * Shared Linker Wrappers (--wrap) for configured_fault & scopes_fault        *
 * ========================================================================== */

enum cs_wrap_mode {
    CS_WRAP_NONE = 0,
    CS_WRAP_CONFIGURED_FAULT = 1,
    CS_WRAP_SCOPES_FAULT = 2,
};

static enum cs_wrap_mode g_cs_wrap_mode = CS_WRAP_NONE;

void *__real_malloc(size_t size);
void *__real_calloc(size_t n, size_t size);
int __real_fcntl(int fd, int command, ...);
int __real_gb_sys_monotonic(uint64_t *now);
int __real_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out);
int __real_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket);
int __real_gb_configured_start(struct gb_configured_module **out, struct gb_reactor *r,
                               struct gb_services *s, const struct gb_declarations *d,
                               uint32_t provider, const struct gb_configured_options *options);
int __real_gb_configured_progress(struct gb_configured_module *m);
int __real_gb_configured_status(const struct gb_configured_module *m,
                                struct gb_configured_status *out);
int __real_gb_configured_wait_deadline(const struct gb_configured_module *m, uint64_t upper,
                                       uint64_t *out);
int __real_gb_configured_stop(struct gb_configured_module *m);
int __real_gb_configured_graceful_stop(struct gb_configured_module *m, uint64_t requested_at);
int __real_gb_configured_destroy(struct gb_configured_module **m);
int __real_gb_configured_diagnostic(const struct gb_configured_module *m, struct gb_wasm_error *e);
int __real_gb_configured_get_model(struct gb_configured_module *m, struct gb_bytes name,
                                   struct gb_model **out);
int __real_gb_configured_deliver(struct gb_configured_module *m, const struct gb_service_result *e);

/* Configured fault state */
static bool cf_fail_allocation;
static unsigned cf_dup_calls, cf_fail_dup, cf_cancel_calls, cf_cancel_failures;
static uint64_t cf_fake_now;
static bool cf_synthetic_retirement;
static unsigned cf_retire_calls;

/* Scopes fault state */
enum sf_mode { SF_NORMAL, SF_BUSY, SF_STALLED, SF_FAIL_START };
struct sf_fake_backend {
    struct gb_configured_status status;
    enum sf_mode mode;
};
static enum sf_mode sf_behavior;
static uint64_t sf_fake_time = 1000;
static unsigned sf_started, sf_destroyed, sf_destroy_failures, sf_duplicate_calls,
    sf_fail_duplicate;
static bool sf_fail_allocation;

void *__wrap_malloc(size_t size);
void *__wrap_malloc(size_t size)
{
    if (g_cs_wrap_mode == CS_WRAP_SCOPES_FAULT && sf_fail_allocation)
        return nullptr;
    return __real_malloc(size);
}

void *__wrap_calloc(size_t n, size_t size);
void *__wrap_calloc(size_t n, size_t size)
{
    if (g_cs_wrap_mode == CS_WRAP_CONFIGURED_FAULT && cf_fail_allocation)
        return nullptr;
    if (g_cs_wrap_mode == CS_WRAP_SCOPES_FAULT && sf_fail_allocation)
        return nullptr;
    return __real_calloc(n, size);
}

int __wrap_fcntl(int fd, int command, ...);
int __wrap_fcntl(int fd, int command, ...)
{
    if (command == F_GETFD || command == F_GETFL || command == F_GETOWN)
        return __real_fcntl(fd, command);
    va_list ap;
    va_start(ap, command);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    if (g_cs_wrap_mode == CS_WRAP_CONFIGURED_FAULT && cf_fail_dup) {
        CHECK(command == F_DUPFD_CLOEXEC);
        if (++cf_dup_calls == cf_fail_dup) {
            errno = EMFILE;
            return -1;
        }
    } else if (g_cs_wrap_mode == CS_WRAP_SCOPES_FAULT && sf_fail_duplicate) {
        CHECK(command == F_DUPFD_CLOEXEC);
        if (++sf_duplicate_calls == sf_fail_duplicate) {
            errno = EMFILE;
            return -1;
        }
    }
    return __real_fcntl(fd, command, arg);
}

int __wrap_gb_sys_monotonic(uint64_t *now);
int __wrap_gb_sys_monotonic(uint64_t *now)
{
    if (g_cs_wrap_mode == CS_WRAP_CONFIGURED_FAULT) {
        *now = cf_fake_now;
        return 0;
    }
    if (g_cs_wrap_mode == CS_WRAP_SCOPES_FAULT) {
        *now = sf_fake_time;
        return 0;
    }
    return __real_gb_sys_monotonic(now);
}

int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out);
int __wrap_gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket target, void *context,
                             gb_ticket *out)
{
    if (g_cs_wrap_mode == CS_WRAP_CONFIGURED_FAULT) {
        ++cf_cancel_calls;
        if (cf_cancel_failures) {
            --cf_cancel_failures;
            *out = 0;
            return -ENOMEM;
        }
    }
    return __real_gb_reactor_cancel(r, owner, target, context, out);
}

int __wrap_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket);
int __wrap_gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket ticket)
{
    if (g_cs_wrap_mode == CS_WRAP_CONFIGURED_FAULT && cf_synthetic_retirement) {
        CHECK(r && owner && ticket);
        ++cf_retire_calls;
        return 0;
    }
    return __real_gb_reactor_retire(r, owner, ticket);
}

int __wrap_gb_configured_start(struct gb_configured_module **out, struct gb_reactor *r,
                               struct gb_services *s, const struct gb_declarations *d,
                               uint32_t provider, const struct gb_configured_options *options);
int __wrap_gb_configured_start(struct gb_configured_module **out, struct gb_reactor *r,
                               struct gb_services *s, const struct gb_declarations *d,
                               uint32_t provider, const struct gb_configured_options *options)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_start(out, r, s, d, provider, options);
    CHECK(r && s && d && options->first_epoch && options->deadline_ns > sf_fake_time);
    ++sf_started;
    *out = nullptr;
    if (sf_behavior == SF_FAIL_START)
        return -ENOEXEC;
    struct sf_fake_backend *b = __real_calloc(1, sizeof(*b));
    CHECK(b);
    b->mode = sf_behavior == SF_BUSY && !provider ? SF_BUSY : sf_behavior;
    b->status.provider_epoch = options->first_epoch + 1;
    *out = (void *)b;
    return 0;
}

int __wrap_gb_configured_progress(struct gb_configured_module *opaque);
int __wrap_gb_configured_progress(struct gb_configured_module *opaque)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_progress(opaque);
    struct sf_fake_backend *b = (void *)opaque;
    if (b->status.closing)
        b->status.closed = true;
    else if (b->mode != SF_STALLED)
        b->status.initialized = true;
    b->status.runnable = !b->status.closing && b->mode == SF_BUSY;
    return 0;
}

int __wrap_gb_configured_status(const struct gb_configured_module *opaque,
                                struct gb_configured_status *out);
int __wrap_gb_configured_status(const struct gb_configured_module *opaque,
                                struct gb_configured_status *out)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_status(opaque, out);
    *out = ((const struct sf_fake_backend *)(const void *)opaque)->status;
    return 0;
}

int __wrap_gb_configured_wait_deadline(const struct gb_configured_module *opaque, uint64_t upper,
                                       uint64_t *out);
int __wrap_gb_configured_wait_deadline(const struct gb_configured_module *opaque, uint64_t upper,
                                       uint64_t *out)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_wait_deadline(opaque, upper, out);
    *out = ((const struct sf_fake_backend *)(const void *)opaque)->status.runnable ? 0 : upper;
    return 0;
}

int __wrap_gb_configured_stop(struct gb_configured_module *opaque);
int __wrap_gb_configured_stop(struct gb_configured_module *opaque)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_stop(opaque);
    ((struct sf_fake_backend *)(void *)opaque)->status.closing = true;
    return 0;
}

int __wrap_gb_configured_graceful_stop(struct gb_configured_module *opaque, uint64_t requested_at);
int __wrap_gb_configured_graceful_stop(struct gb_configured_module *opaque, uint64_t requested_at)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_graceful_stop(opaque, requested_at);
    CHECK(requested_at <= sf_fake_time);
    ((struct sf_fake_backend *)(void *)opaque)->status.closing = true;
    return 0;
}

int __wrap_gb_configured_destroy(struct gb_configured_module **opaque);
int __wrap_gb_configured_destroy(struct gb_configured_module **opaque)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_destroy(opaque);
    if (!*opaque)
        return 0;
    CHECK(((struct sf_fake_backend *)(void *)*opaque)->status.closed);
    if (sf_destroy_failures) {
        --sf_destroy_failures;
        return -EAGAIN;
    }
    ++sf_destroyed;
    free(*opaque);
    *opaque = nullptr;
    return 0;
}

int __wrap_gb_configured_diagnostic(const struct gb_configured_module *m, struct gb_wasm_error *e);
int __wrap_gb_configured_diagnostic(const struct gb_configured_module *m, struct gb_wasm_error *e)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_diagnostic(m, e);
    return -ENODATA;
}

int __wrap_gb_configured_get_model(struct gb_configured_module *m, struct gb_bytes name,
                                   struct gb_model **out);
int __wrap_gb_configured_get_model(struct gb_configured_module *m, struct gb_bytes name,
                                   struct gb_model **out)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_get_model(m, name, out);
    *out = nullptr;
    return -ENOENT;
}

int __wrap_gb_configured_deliver(struct gb_configured_module *m, const struct gb_service_result *e);
int __wrap_gb_configured_deliver(struct gb_configured_module *m, const struct gb_service_result *e)
{
    if (g_cs_wrap_mode != CS_WRAP_SCOPES_FAULT)
        return __real_gb_configured_deliver(m, e);
    CHECK(m && e);
    return 0;
}

static unsigned cs_descriptors(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    CHECK(closedir(d) == 0);
    return n;
}

static uint64_t cs_aot_deadline(void)
{
    return test_now() + UINT64_C(30'000'000'000);
}

/* ========================================================================== *
 * 1. configured_test + configured_block + configured_workspace               *
 * ========================================================================== */

static struct gb_reactor *cfg_reactor;
static struct gb_services *cfg_services;
static struct gb_configured_module *cfg_instances[2];
static struct gb_declarations *cfg_declarations[2];

static void cfg_progress(void)
{
    for (unsigned i = 0; i < 2; ++i)
        if (cfg_instances[i])
            CHECK(gb_configured_progress(cfg_instances[i]) == 0);
    CHECK(gb_services_progress(cfg_services) == 0);
    struct gb_service_result event;
    for (unsigned n = 0; n < 64; ++n) {
        int got = gb_services_next(cfg_services, &event);
        CHECK(got >= 0);
        if (!got)
            break;
        struct gb_configured_module *target = nullptr;
        for (unsigned i = 0; i < 2; ++i)
            if (cfg_instances[i]) {
                struct gb_configured_status status;
                CHECK(gb_configured_status(cfg_instances[i], &status) == 0);
                if (status.provider_epoch == event.owner)
                    target = cfg_instances[i];
            }
        CHECK(target);
        int r = gb_configured_deliver(target, &event);
        CHECK(r == 0 || r == -EAGAIN);
        if (r == -EAGAIN)
            CHECK(gb_services_defer(cfg_services, event.owner, event.capability, event.operation) ==
                  0);
    }
}

static void cfg_turn(uint64_t end)
{
    cfg_progress();
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(cfg_services, wake, &wake) == 0);
    for (unsigned i = 0; i < 2; ++i)
        if (cfg_instances[i])
            CHECK(gb_configured_wait_deadline(cfg_instances[i], wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(cfg_reactor, events, 32, wake, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static struct gb_declarations *cfg_prepare(const char *text)
{
    struct gb_schema_error error;
    int fd;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)}, 1 << 24, &error);
    if (r)
        fprintf(stderr, "declaration %d at %u: %s\n%s\n", r, error.start, error.message, text);
    CHECK(!r);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 24) == 0 && close(fd) == 0);
    return d;
}

static struct gb_declarations *cfg_compile(unsigned mode)
{
    char text[2048];
    snprintf(text, sizeof(text),
             "schema 1\n"
             "provider p module=\"bundle:%s\" { (array)imports %s; config interval=\"5ms\" %s; "
             "grants { stats kind=%s { config path=\"%s\" %s=\"4KiB\" }; schedule kind=timer { "
             "config minimum_period=\"1ms\" } } }\n"
             "view main type=text format=\"{used:iec}\" { source provider=p table=summary }\n"
             "output view=main\n",
             mode == 1 ? "missing.wasm" : "memory.wasm", mode == 4 ? "" : "bar.monotonic_ns",
             mode == 5 ? " unknown=#true" : "", mode == 3 ? "bus" : "snapshot",
             mode == 2 ? "fifo" : "meminfo", mode == 3 ? "receive_bytes" : "max_bytes");
    return cfg_prepare(text);
}

static struct gb_configured_status cfg_await(unsigned i, bool closed)
{
    uint64_t end = test_deadline();
    for (;;) {
        cfg_progress();
        struct gb_configured_status status;
        CHECK(gb_configured_status(cfg_instances[i], &status) == 0);
        if (closed ? status.closed : status.initialized || status.closed)
            return status;
        if (test_now() >= end) {
            struct gb_reactor_stats rs;
            struct gb_service_stats ss;
            CHECK(gb_reactor_get_stats(cfg_reactor, &rs) == 0 &&
                  gb_services_stats(cfg_services, &ss) == 0);
            fprintf(stderr,
                    "await %u closed=%u: error=%d closing=%u initialized=%u files=%u attached=%u "
                    "worker_closed=%u runnable=%u ops=%llu sources=%llu kernel=%llu timers=%llu "
                    "caps=%llu ready=%llu retiring=%llu\n",
                    i, closed, status.error, status.closing, status.initialized,
                    status.pending_files, status.module.attached, status.module.closed,
                    status.runnable, (unsigned long long)rs.operations,
                    (unsigned long long)rs.sources, (unsigned long long)rs.kernel_requests,
                    (unsigned long long)rs.timers, (unsigned long long)ss.capabilities,
                    (unsigned long long)ss.ready, (unsigned long long)ss.pending_owners);
            CHECK(false);
        }
        cfg_turn(end);
    }
}

static struct gb_model *cfg_await_model(void)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_model *model;
        int r = gb_configured_get_model(cfg_instances[0], GB_BYTES_LITERAL("summary"), &model);
        CHECK(r == 0 || r == -ENOENT);
        if (!r)
            return model;
        CHECK(test_now() < end);
        cfg_turn(end);
    }
}

static void cfg_used(struct gb_model *model)
{
    uint32_t row, column;
    struct gb_model_value value;
    CHECK(gb_model_find_row(model, 0, &row) == 0 &&
          gb_model_find_column(model, GB_BYTES_LITERAL("used"), &column) == 0 &&
          gb_model_get(model, row, column, &value) == 0 && value.present &&
          value.integer == 4 * 1024 * 1024);
}

static void run_configured_block(void)
{
    char compiler[PATH_MAX], worker[PATH_MAX], preparer[PATH_MAX], block_wasm[PATH_MAX];
    gb_test_build_path(compiler, sizeof(compiler), "libexec/gaybar-compiler");
    gb_test_build_path(worker, sizeof(worker), "gaybar-worker");
    gb_test_build_path(preparer, sizeof(preparer), "libexec/gaybar-prepare");
    gb_test_build_path(block_wasm, sizeof(block_wasm), "tests/wasm/block_probe.wasm");

    unsigned before = cs_descriptors();
    char path[] = "/tmp/gaybar-configured-disk-XXXXXX";
    CHECK(mkdtemp(path));
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dir >= 0);
    int cache = gb_test_open_seeded_cache(dir, "cache");
    int disk = openat(dir, "volume", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    uint64_t size = (UINT64_C(1) << 32) + (1u << 20);
    CHECK(cache >= 0 && disk >= 0 && !ftruncate(disk, (off_t)size) &&
          !symlinkat("volume", dir, "link") && !mkdirat(dir, "sub", 0700) &&
          !symlinkat("../volume", dir, "sub/link"));
    char *program = realpath(block_wasm, nullptr);
    CHECK(program);
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&cfg_reactor, &ring, &diagnostic) &&
          !gb_services_create(&cfg_services, cfg_reactor));
    struct gb_configured_options options = {.compiler = compiler,
                                            .worker = worker,
                                            .preparer = preparer,
                                            .config_directory = dir,
                                            .bundle_directory = -1,
                                            .cache_directory = cache,
                                            .file_parallelism = 1,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 20};
    char outside[256];
    const char *leaf = strrchr(path, '/') + 1;
    CHECK(snprintf(outside, sizeof(outside), "../%s/volume", leaf) > 0);
    const char *paths[] = {"volume", "volume", "link",   outside, "sub/link",
                           "volume", "volume", "volume", "volume"};
    const int errors[] = {0, 0, -ELOOP, -EXDEV, -ELOOP, -EWOULDBLOCK, -EINVAL, 0, 0};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        bool writable = i != 1;
        if (i == 5)
            CHECK(!flock(disk, LOCK_SH | LOCK_NB));
        if (i == 6)
            CHECK(!ftruncate(disk, 513));
        if (i == 7)
            CHECK(!ftruncate(disk, (off_t)size));
        char text[4096];
        int n = snprintf(
            text, sizeof(text),
            "schema 1\n"
            "provider p module=\"%s\" {\n"
            "    limits pending_events=1 memory_pages=64 output_bytes=\"110KiB\" "
            "shutdown_grace=\"%s\"\n"
            "    grants { disk kind=block { config path=\"%s\" chunk_bytes=98305 writable=%s } }\n"
            "}\n"
            "view v type=text text=\"\"\n"
            "output view=v\n",
            program, i == 8 ? "1h" : "50ms", paths[i], writable ? "#true" : "#false");
        CHECK(n > 0 && (size_t)n < sizeof(text));
        cfg_declarations[0] = cfg_prepare(text);
        options.first_epoch = 10 + 10 * i;
        options.deadline_ns = test_now() + UINT64_C(30000000000);
        CHECK(!gb_configured_start(&cfg_instances[0], cfg_reactor, cfg_services,
                                   cfg_declarations[0], 0, &options));
        struct gb_configured_status status = cfg_await(0, false);
        CHECK(status.error == errors[i]);
        if (!errors[i]) {
            CHECK(status.initialized && !status.closed && flock(disk, LOCK_EX | LOCK_NB) < 0 &&
                  errno == EWOULDBLOCK);
            if (writable)
                CHECK(flock(disk, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK);
            else
                CHECK(!flock(disk, LOCK_SH | LOCK_NB) && !flock(disk, LOCK_UN));
            struct gb_model *model = cfg_await_model();
            struct gb_model_value value;
            uint32_t row, column;
            CHECK(!gb_model_find_row(model, 1, &row) &&
                  !gb_model_find_column(model, GB_BYTES_LITERAL("capacity"), &column) &&
                  !gb_model_get(model, row, column, &value) && value.present &&
                  value.integer == size);
            gb_model_release(model);
            if (i >= 7) {
                CHECK(!gb_configured_graceful_stop(cfg_instances[0], test_now()) &&
                      !gb_configured_progress(cfg_instances[0]));
                CHECK(flock(disk, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
            }
            if (i != 7)
                CHECK(!gb_configured_stop(cfg_instances[0]));
            status = cfg_await(0, true);
            CHECK(status.error == (i == 7 ? -ETIMEDOUT : 0));
            uint8_t data[98307];
            CHECK(pread(disk, data, sizeof(data), (off_t)(UINT64_C(1) << 32) + 6) == sizeof(data) &&
                  !data[0] && !data[sizeof(data) - 1]);
            for (uint32_t j = 0; j < 98305; ++j) {
                uint8_t expected =
                    j + 7 >= 16384 && j + 7 < 20480 ? 0 : (uint8_t)((j >> 7) ^ (13u * j + 19u));
                CHECK(data[j + 1] == expected);
            }
        }
        CHECK(status.closed && !gb_configured_destroy(&cfg_instances[0]));
        gb_declarations_destroy(&cfg_declarations[0]);
        CHECK(!flock(disk, LOCK_EX | LOCK_NB) && !flock(disk, LOCK_UN));
    }
    free(program);
    CHECK(!gb_services_destroy(&cfg_services) && !gb_reactor_destroy(&cfg_reactor));
    gb_test_wipe_dir(cache);
    CHECK(!close(cache) && !unlinkat(dir, "cache", AT_REMOVEDIR) && !unlinkat(dir, "link", 0) &&
          !unlinkat(dir, "sub/link", 0) && !unlinkat(dir, "sub", AT_REMOVEDIR) &&
          !unlinkat(dir, "volume", 0) && !close(disk) && !close(dir) && !rmdir(path) &&
          cs_descriptors() == before);
    puts("configured WAMR disk: writable and read-only boots of the provider, >4 GiB offsets, "
         "bounded multi-turn FUA write, discard, flush, persisted readback and locked-file "
         "lifecycle passed");
}

static struct gb_model *workspace_model(const char *name)
{
    struct gb_model *m;
    int r = gb_configured_get_model(
        cfg_instances[0], (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &m);
    CHECK(!r || r == -ENOENT || r == -EAGAIN);
    return r ? nullptr : m;
}

static bool workspace_contains(struct gb_model *m, const char *column, const char *needle,
                               bool print)
{
    uint32_t col;
    CHECK(!gb_model_find_column(
        m, (struct gb_bytes){(const uint8_t *)column, (uint32_t)strlen(column)}, &col));
    uint32_t rows = gb_model_rows(m);
    bool have = false;
    for (uint32_t i = 0; i < rows; ++i) {
        struct gb_model_value v;
        CHECK(!gb_model_get(m, i, col, &v) && v.present && v.kind == GB_VALUE_TEXT);
        if (print && v.text.length)
            fprintf(stderr, "%.*s\n", (int)v.text.length, (const char *)v.text.data);
        if (v.text.length >= strlen(needle) &&
            memmem(v.text.data, v.text.length, needle, strlen(needle)))
            have = true;
    }
    return have;
}

static void workspace_poll(uint64_t end)
{
    uint64_t wake;
    CHECK(!gb_configured_wait_deadline(cfg_instances[0], end, &wake) &&
          !gb_services_wait_deadline(cfg_services, wake, &wake));
    struct gb_io_event e[32];
    size_t n;
    CHECK(!gb_reactor_poll(cfg_reactor, e, 32, wake, &n));
    for (size_t i = 0; i < n; ++i)
        CHECK(!gb_event_dispatch(&e[i]));
}

static void workspace_await(const char *table, const char *column, const char *needle)
{
    uint64_t end = test_now() + UINT64_C(150000000000), revision = UINT64_MAX;
    for (;;) {
        cfg_progress();
        struct gb_configured_status s;
        CHECK(!gb_configured_status(cfg_instances[0], &s));
        bool expired = test_now() >= end;
        if (s.error || s.closed || expired) {
            struct gb_wasm_error diag = {};
            (void)gb_configured_diagnostic(cfg_instances[0], &diag);
            fprintf(stderr,
                    "await %s/%s error=%d fatal=%d stage=%d guest=%d %s revision=%llu wake=%llu "
                    "busy=%d\n",
                    table, needle, s.error, s.module.provider.fatal_error, diag.stage,
                    diag.guest_status, diag.detail, (unsigned long long)s.module.provider.revision,
                    (unsigned long long)s.module.provider.compute_wake_ns, s.module.provider.busy);
        }
        if (s.initialized && (revision != s.module.provider.revision || expired)) {
            revision = s.module.provider.revision;
            struct gb_model *m = workspace_model(table);
            if (m) {
                bool match = workspace_contains(m, column, needle, expired);
                gb_model_release(m);
                if (match) {
                    printf("observed %s/%s\n", table, needle);
                    fflush(stdout);
                    return;
                }
            }
            m = workspace_model("summary");
            if (m) {
                bool failed = workspace_contains(m, "phase", "failed", false);
                if (failed) {
                    struct gb_model_value v;
                    uint32_t col;
                    CHECK(!gb_model_find_column(m, GB_BYTES_LITERAL("errno"), &col) &&
                          !gb_model_get(m, 0, col, &v));
                    fprintf(stderr, "workspace errno=%llu\n", (unsigned long long)v.integer);
                }
                gb_model_release(m);
                CHECK(!failed);
            }
        }
        CHECK(!expired && !s.error && !s.closed);
        workspace_poll(end);
    }
}

static void workspace_action(uint64_t epoch, const char *name, const char *text)
{
    struct gb_config_value nodes[2] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, text ? 1u : 0u}},
        {.key = GB_BYTES_LITERAL("text"),
         .kind = GB_CONFIG_STRING,
         .text = {(const uint8_t *)text, text ? (uint32_t)strlen(text) : 0}}};
    uint32_t named = (uint32_t)strlen(name), config = 0;
    uint8_t image[8192];
    gb_put_u32(image, named);
    memcpy(image + 4, name, named);
    CHECK(!gb_config_encode(image + 4 + named, (uint32_t)sizeof(image) - 4 - named, nodes,
                            text ? 2 : 1, 0, &config, nullptr));
    struct gb_action a;
    CHECK(!gb_action_open(&a, (struct gb_bytes){image, 4 + named + config}));
    struct gb_action_handle h;
    CHECK(!gb_configured_action_submit_borrowed(cfg_instances[0], epoch, &a, &h));
    uint64_t end = test_now() + UINT64_C(15000000000);
    for (;;) {
        cfg_progress();
        struct gb_action_result outcome;
        int r = gb_configured_action_status(cfg_instances[0], h, &outcome);
        if (!r) {
            if (outcome.outcome != GB_ACTION_SUCCEEDED)
                fprintf(stderr, "action %s status=%d outcome=%d\n", name, outcome.status,
                        outcome.outcome);
            CHECK(outcome.outcome == GB_ACTION_SUCCEEDED && !outcome.status &&
                  !gb_configured_action_release(cfg_instances[0], h));
            return;
        }
        CHECK(r == -EINPROGRESS && test_now() < end);
        workspace_poll(end);
    }
}

static void workspace_cursor(uint32_t row, uint32_t column, uint64_t byte)
{
    uint64_t end = test_now() + UINT64_C(30000000000);
    for (;;) {
        cfg_progress();
        struct gb_model *screen = workspace_model("console");
        uint32_t field;
        struct gb_model_value cell, offset;
        bool have = screen && !gb_model_find_column(screen, GB_BYTES_LITERAL("cursor"), &field) &&
                    !gb_model_get(screen, row, field, &cell) && cell.present &&
                    cell.integer == column;
        if (have)
            CHECK(!gb_model_find_column(screen, GB_BYTES_LITERAL("cursor_byte"), &field) &&
                  !gb_model_get(screen, row, field, &offset) && offset.present &&
                  offset.integer == byte);
        gb_model_release(screen);
        if (have)
            return;
        CHECK(test_now() < end);
        workspace_poll(end);
    }
}

static void workspace_park(void)
{
    uint64_t end = test_deadline();
    for (;;) {
        cfg_progress();
        struct gb_configured_status s;
        uint64_t wake;
        CHECK(!gb_configured_status(cfg_instances[0], &s) &&
              !gb_configured_wait_deadline(cfg_instances[0], UINT64_MAX, &wake) && !s.error);
        if (!s.module.provider.busy && !s.runnable && wake == UINT64_MAX)
            break;
        CHECK(test_now() < end);
        workspace_poll(end);
    }
    struct gb_compute_usage before, after;
    CHECK(!gb_configured_compute_usage(cfg_instances[0], &before));
    uint64_t settle = test_now() + 50000000;
    while (test_now() < settle) {
        workspace_poll(settle);
        cfg_progress();
    }
    CHECK(!gb_configured_compute_usage(cfg_instances[0], &after) && before.steps == after.steps &&
          before.attempts == after.attempts && !after.ceiling);
}

static int configured_workspace(char **argv)
{
    unsigned before = cs_descriptors();
    int root = open(argv[8], O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0 && !mkdirat(root, "provider-test-cache", 0700));
    int cache = openat(root, "provider-test-cache", O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0);
    char *wasm = realpath(argv[5], nullptr), *firmware = realpath(argv[6], nullptr),
         *kernel = realpath(argv[7], nullptr);
    CHECK(wasm && firmware && kernel);
    char text[8192];
    const char *budget = getenv("GB_WORKSPACE_TEST_MAX_ATTEMPTS");
    unsigned long ceiling = UINT32_MAX;
    if (budget) {
        char *end;
        errno = 0;
        ceiling = strtoul(budget, &end, 10);
        CHECK(*budget && !*end && !errno && ceiling && ceiling <= UINT32_MAX);
    }
    int len = snprintf(
        text, sizeof(text),
        "schema 1\n"
        "provider guest module=\"%s\" {\n"
        "    imports bar.monotonic_ns bar.entropy\n"
        "    config rows=28 columns=100 publish_interval=\"25ms\" max_attempts=%lu\n"
        "    limits cpu_share=0.8 slice_target=\"%s\" memory_pages=8192 input_bytes=\"272KiB\" "
        "output_bytes=\"256KiB\" pending_events=2 call_timeout=\"10s\" startup_timeout=\"90s\" "
        "shutdown_grace=\"45s\"\n"
        "    grants {\n"
        "        disk kind=block { config path=\"guest/workspace.ext4\" writable=#true }\n"
        "        firmware kind=asset { config path=\"%s\" chunk_bytes=\"32KiB\" }\n"
        "        kernel kind=asset { config path=\"%s\" chunk_bytes=\"256KiB\" }\n"
        "        time kind=clock\n"
        "    }\n"
        "}\n"
        "view v type=text text=workspace\n"
        "output view=v\n",
        wasm, ceiling, getenv("GB_WORKSPACE_TEST_FIXED") ? "10s" : "2ms", firmware, kernel);
    free(wasm);
    free(firmware);
    free(kernel);
    CHECK(len > 0 && (size_t)len < sizeof(text));
    cfg_declarations[0] = cfg_prepare(text);
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diag;
    CHECK(!gb_reactor_create(&cfg_reactor, &ring, &diag) &&
          !gb_services_create(&cfg_services, cfg_reactor));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1000);
    for (unsigned round = 0; round < 2; ++round) {
        uint64_t base;
        CHECK(!gb_epoch_reserve(&epochs, 8, &base));
        struct gb_configured_options o = {.compiler = argv[1],
                                          .worker = argv[2],
                                          .preparer = argv[3],
                                          .epochs = &epochs,
                                          .config_directory = root,
                                          .bundle_directory = -1,
                                          .cache_directory = cache,
                                          .file_parallelism = 2,
                                          .service_budget = 2u << 20,
                                          .allocation_budget = 2u << 20,
                                          .first_epoch = base,
                                          .deadline_ns = test_now() + UINT64_C(90000000000)};
        CHECK(!gb_configured_start(&cfg_instances[0], cfg_reactor, cfg_services,
                                   cfg_declarations[0], 0, &o));
        workspace_await("summary", "phase", "off");
        struct gb_configured_status status;
        CHECK(!gb_configured_status(cfg_instances[0], &status));
        workspace_action(status.provider_epoch, "start", nullptr);
        workspace_await("console", "text", "workspace #");
        workspace_action(status.provider_epoch, "pause", nullptr);
        workspace_await("summary", "phase", "paused");
        workspace_park();
        workspace_action(status.provider_epoch, "input", "stty -echo\r");
        workspace_action(status.provider_epoch, "resume", nullptr);
        workspace_action(status.provider_epoch, "input", "uname -rm; pwd\r");
        workspace_await("console", "text", "6.18.60 riscv64");
        workspace_await("console", "text", "/workspace");
        if (!round)
            workspace_action(status.provider_epoch, "input",
                             "printf 'Gaybar durable workspace\\n' > provider-persisted; sync; "
                             "fstrim /; sha256sum provider-persisted\r");
        else
            workspace_action(status.provider_epoch, "input", "sha256sum provider-persisted\r");
        workspace_await("console", "text",
                        "bb21a936990c613aeb621b3838a061e9eea4d5a6c71f0a1904a8b2fac0b392a6");
        static const char cluster[] = "A界e"
                                      "\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81"
                                      "\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81"
                                      "Z";
        char command[192], expected[96];
        CHECK(snprintf(command, sizeof(command),
                       "printf '\\033[2J\\033[H\\033[3;5H'; printf '%s'; read -r x; "
                       "printf '\\033[3;7H'; read -r x; printf '\\033[3;40H'; sleep 120\r",
                       cluster) > 0);
        CHECK(snprintf(expected, sizeof(expected), "    %s", cluster) > 0);
        workspace_action(status.provider_epoch, "input", command);
        workspace_await("console", "text", expected);
        struct gb_model *screen = workspace_model("console");
        uint32_t cursor;
        struct gb_model_value cv;
        CHECK(screen && !gb_model_find_column(screen, GB_BYTES_LITERAL("cursor"), &cursor) &&
              !gb_model_get(screen, 2, cursor, &cv) && cv.present && cv.integer == 9);
        CHECK(!gb_model_find_column(screen, GB_BYTES_LITERAL("cursor_byte"), &cursor) &&
              !gb_model_get(screen, 2, cursor, &cv) && cv.present &&
              cv.integer == strlen(expected));
        gb_model_release(screen);
        workspace_action(status.provider_epoch, "input", "\r");
        workspace_cursor(2, 6, 5);
        workspace_action(status.provider_epoch, "input", "\r");
        workspace_cursor(2, 39, strlen(expected) + 30);
        if (!round) {
            workspace_action(status.provider_epoch, "shutdown", nullptr);
            workspace_await("summary", "phase", "halted");
            CHECK(!gb_configured_stop(cfg_instances[0]));
        } else
            CHECK(!gb_configured_graceful_stop(cfg_instances[0], test_now()));
        uint64_t end = test_now() + UINT64_C(55000000000);
        for (;;) {
            cfg_progress();
            CHECK(!gb_configured_status(cfg_instances[0], &status) && test_now() < end);
            if (status.closed)
                break;
            workspace_poll(end);
        }
        if (round)
            CHECK(status.module.provider.quiesced && !status.module.provider.quiesce_error);
        struct gb_compute_usage usage;
        CHECK(!gb_configured_compute_usage(cfg_instances[0], &usage) && usage.steps &&
              usage.calls >= usage.steps && usage.attempts > 1000000 && usage.cpu_ns);
        printf("round=%u calls=%llu steps=%llu attempts=%llu worker_cpu_ns=%llu estimate=%u\n",
               round, (unsigned long long)usage.calls, (unsigned long long)usage.steps,
               (unsigned long long)usage.attempts, (unsigned long long)usage.cpu_ns,
               usage.estimate);
        CHECK(!status.error && !gb_configured_destroy(&cfg_instances[0]));
    }
    gb_declarations_destroy(&cfg_declarations[0]);
    CHECK(!gb_services_destroy(&cfg_services) && !gb_reactor_destroy(&cfg_reactor));
    gb_test_wipe_dir(cache);
    CHECK(!close(cache) && !unlinkat(root, "provider-test-cache", AT_REMOVEDIR) && !close(root) &&
          cs_descriptors() == before);
    puts("configured workspace: two independent WAMR provider boots, CPU scheduling, real VT, "
         "pause/resume, independent poweroff and persisted SHA-256 passed");
    return 0;
}

static void test_seeded_block_provisioning(int root, int cache, const char *compiler,
                                           const char *worker, const char *preparer)
{
    CHECK(mkdirat(root, "workspace", 0700) == 0 && mkdirat(root, "real_dir", 0700) == 0 &&
          symlinkat("real_dir", root, "evil_guest") == 0);

    const off_t seed_size = (off_t)64 << 20;
    int sfd = openat(root, "workspace/workspace.ext4", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(sfd >= 0 && ftruncate(sfd, seed_size) == 0);
    uint8_t head_pat[4096], mid_pat[8192];
    for (size_t i = 0; i < sizeof(head_pat); ++i)
        head_pat[i] = (uint8_t)(0xa5u ^ (i * 7u));
    for (size_t i = 0; i < sizeof(mid_pat); ++i)
        mid_pat[i] = (uint8_t)(0x3cu ^ (i * 13u + 1u));
    CHECK(pwrite(sfd, head_pat, sizeof(head_pat), 0) == (ssize_t)sizeof(head_pat) &&
          pwrite(sfd, mid_pat, sizeof(mid_pat), (off_t)32 << 20) == (ssize_t)sizeof(mid_pat) &&
          close(sfd) == 0);
    CHECK(symlinkat("workspace.ext4", root, "workspace/seed_link.ext4") == 0);

    const off_t dense_size = (off_t)4 << 20;
    int dfd = openat(root, "workspace/dense.ext4", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(dfd >= 0);
    uint8_t zero_chunk[65536] = {};
    for (off_t off = 0; off < dense_size; off += (off_t)sizeof(zero_chunk))
        CHECK(pwrite(dfd, zero_chunk, sizeof(zero_chunk), off) == (ssize_t)sizeof(zero_chunk));
    CHECK(pwrite(dfd, head_pat, sizeof(head_pat), 4096) == (ssize_t)sizeof(head_pat) &&
          close(dfd) == 0);

    struct gb_configured_options opts = {.compiler = compiler,
                                         .worker = worker,
                                         .preparer = preparer,
                                         .config_directory = root,
                                         .bundle_directory = root,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .allocation_budget = 2 << 20,
                                         .service_budget = 2 << 20,
                                         .first_epoch = 500,
                                         .deadline_ns = test_deadline()};

    const char *quota_kdl =
        "schema 1\nprovider p module=bundle:memory.wasm {\n"
        " (array)imports bar.monotonic_ns\n config interval=\"5ms\"\n"
        " limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n grants {\n"
        " stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
        " schedule kind=timer { config minimum_period=\"1ms\" }\n"
        " asset kind=asset { config path=\"workspace/dense.ext4\" chunk_bytes=512 }\n"
        " left kind=block { config path=\"quota-left.ext4\" writable=#true chunk_bytes=512 "
        "seed=\"bundle:workspace/dense.ext4\" }\n"
        " right kind=block { config path=\"quota-right.ext4\" writable=#true chunk_bytes=512 "
        "seed=\"bundle:workspace/dense.ext4\" }\n }\n}\n"
        "view main type=text text=ok\noutput view=main\n";
    cfg_declarations[1] = cfg_prepare(quota_kdl);
    const struct gb_decl_provider_plan *quota_plan =
        gb_declarations_provider_plan(cfg_declarations[1], 0);
    size_t proof_control;
    CHECK(!gb_worker_preparer_storage(GB_SOURCE_REPLY, &proof_control));
    for (uint32_t width = 1; width <= 4; width *= 4) {
        struct gb_configured_options limited = opts;
        limited.first_epoch = 1200 + width * 16;
        limited.file_parallelism = width;
        limited.deadline_ns = test_now() + UINT64_C(15000000000);
        size_t fixed = sizeof(struct gb_configured_module) + width * sizeof(struct file_job) +
                       quota_plan->grant_count * sizeof(struct gb_provider_grant) +
                       quota_plan->file_count * sizeof(struct gb_file_stamp);
        /* Paths and seed state fit beside one control. Two supervisor allocations cannot fit. */
        CHECK(proof_control > 256);
        limited.allocation_budget = fixed + proof_control + 256;
        CHECK(!gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services,
                                   cfg_declarations[1], 0, &limited));
        struct gb_configured_module *m = cfg_instances[1];
        bool content_seen = false, seed_seen = false, parked = false;
        struct gb_configured_status state;
        for (;;) {
            cfg_progress();
            CHECK(!gb_configured_status(m, &state) && !state.error &&
                  test_now() < limited.deadline_ns);
            CHECK(m->allocation + m->seed_bytes + m->pool.reserved * m->proof_bytes <=
                  limited.allocation_budget);
            content_seen |= m->pool.reserved > 0;
            seed_seen |= m->seed_bytes > 0;
            parked |=
                m->waiting_seeds > 0 || (m->seed_bytes && !m->pool.allowed && !m->pool.active);
            if (state.initialized)
                break;
            cfg_turn(limited.deadline_ns);
        }
        CHECK(content_seen && seed_seen && parked && !m->seed_bytes && !m->pool.reserved);
        CHECK(!gb_configured_stop(m));
        CHECK(!cfg_await(1, true).error && !gb_configured_destroy(&cfg_instances[1]));
        struct stat left, right;
        CHECK(!fstatat(root, "quota-left.ext4", &left, 0) &&
              !fstatat(root, "quota-right.ext4", &right, 0) && left.st_size == dense_size &&
              right.st_size == dense_size && !unlinkat(root, "quota-left.ext4", 0) &&
              !unlinkat(root, "quota-right.ext4", 0));
    }
    gb_declarations_destroy(&cfg_declarations[1]);

    const char *auto_kdl =
        "schema 1\n"
        "provider p module=bundle:memory.wasm {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config interval=\"5ms\"\n"
        "    limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
        "    grants {\n"
        "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
        "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
        "        disk kind=block { config path=\"guest/workspace.ext4\" chunk_bytes=4096 "
        "writable=#true seed=\"bundle:workspace/workspace.ext4\" }\n"
        "        dense kind=block { config path=\"nested/sub/dense.ext4\" chunk_bytes=4096 "
        "writable=#true seed=\"bundle:workspace/dense.ext4\" }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main\n";

    cfg_declarations[1] = cfg_prepare(auto_kdl);
    CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1], 0,
                              &opts) == 0);
    struct gb_configured_status st = cfg_await(1, false);
    CHECK(st.initialized && !st.error && !st.closing);

    struct stat gst = {}, dst = {};
    CHECK(fstatat(root, "guest/workspace.ext4", &gst, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(gst.st_mode) && gst.st_size == seed_size);
    CHECK((uint64_t)gst.st_blocks * 512ULL <= (256ULL << 10));
    ino_t seeded_ino = gst.st_ino;

    CHECK(fstatat(root, "nested/sub/dense.ext4", &dst, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(dst.st_mode) && dst.st_size == dense_size &&
          (uint64_t)dst.st_blocks * 512ULL <= (128ULL << 10));

    CHECK(gb_configured_stop(cfg_instances[1]) == 0);
    st = cfg_await(1, true);
    CHECK(!st.error && gb_configured_destroy(&cfg_instances[1]) == 0);

    int check_fd = openat(root, "guest/workspace.ext4", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(check_fd >= 0);
    uint8_t verify_head[4096], verify_mid[8192], verify_hole[4096];
    CHECK(pread(check_fd, verify_head, sizeof(verify_head), 0) == (ssize_t)sizeof(verify_head) &&
          memcmp(verify_head, head_pat, sizeof(head_pat)) == 0);
    CHECK(pread(check_fd, verify_mid, sizeof(verify_mid), (off_t)32 << 20) ==
              (ssize_t)sizeof(verify_mid) &&
          memcmp(verify_mid, mid_pat, sizeof(mid_pat)) == 0);
    CHECK(pread(check_fd, verify_hole, sizeof(verify_hole), (off_t)16 << 20) ==
          (ssize_t)sizeof(verify_hole));
    for (size_t i = 0; i < sizeof(verify_hole); ++i)
        CHECK(verify_hole[i] == 0);

    const char user_marker[] = "USER-PERSISTED-EXT4-MARKER";
    CHECK(pwrite(check_fd, user_marker, sizeof(user_marker), 0) == (ssize_t)sizeof(user_marker) &&
          close(check_fd) == 0);

    opts.first_epoch = 530;
    opts.deadline_ns = test_deadline();
    CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1], 0,
                              &opts) == 0);
    st = cfg_await(1, false);
    CHECK(st.initialized && !st.error);
    CHECK(gb_configured_stop(cfg_instances[1]) == 0);
    st = cfg_await(1, true);
    CHECK(!st.error && gb_configured_destroy(&cfg_instances[1]) == 0);
    gb_declarations_destroy(&cfg_declarations[1]);

    check_fd = openat(root, "guest/workspace.ext4", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    char read_marker[sizeof(user_marker)] = {};
    CHECK(check_fd >= 0 && fstat(check_fd, &gst) == 0 && gst.st_ino == seeded_ino &&
          pread(check_fd, read_marker, sizeof(read_marker), 0) == (ssize_t)sizeof(read_marker) &&
          memcmp(read_marker, user_marker, sizeof(user_marker)) == 0 && close(check_fd) == 0);

    const char *bad_seed_kdl =
        "schema 1\n"
        "provider p module=bundle:memory.wasm scope=global start=eager {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config interval=\"5ms\"\n"
        "    limits memory_pages=64 input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
        "    grants { disk kind=block { config path=\"guest/never_created.ext4\" chunk_bytes=4096 "
        "writable=#true seed=\"bundle:workspace/nonexistent.ext4\" } }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main\n";
    cfg_declarations[1] = cfg_prepare(bad_seed_kdl);
    const struct gb_decl_grant *bg = gb_declarations_provider_grant(cfg_declarations[1], 0, 0);
    CHECK(bg && bg->file.seed_source != GB_SCHEMA_NONE &&
          bg->file.seed_source != bg->file.path_source);

    opts.first_epoch = 560;
    opts.deadline_ns = test_deadline();
    CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1], 0,
                              &opts) == 0);
    st = cfg_await(1, true);
    CHECK(st.error == -ENOENT && st.error_source == bg->file.seed_source);
    CHECK(fstatat(root, "guest/never_created.ext4", &gst, AT_SYMLINK_NOFOLLOW) < 0 &&
          errno == ENOENT);
    CHECK(gb_configured_destroy(&cfg_instances[1]) == 0);

    struct gb_epoch_allocator sc_epochs;
    gb_epoch_init(&sc_epochs, 700);
    struct gb_scope_budget sc_budget;
    gb_scope_budget_init(&sc_budget, (struct gb_scope_limits){8, 16ULL << 20, 128ULL << 20});
    struct gb_scopes_options sc_opts = {.backend = opts,
                                        .epochs = &sc_epochs,
                                        .budget = &sc_budget,
                                        .metadata_bytes = 1u << 20,
                                        .starting_limit = 2,
                                        .admission_timeout_ns = UINT64_C(15'000'000'000)};
    struct gb_scopes *sc = nullptr;
    CHECK(gb_scopes_create(&sc, cfg_reactor, cfg_services, cfg_declarations[1], &sc_opts) == 0);
    struct gb_scope_lease sc_lease = {};
    CHECK(gb_scopes_acquire(sc, 0, (struct gb_scope_contexts){}, &sc_lease) == 0);
    uint64_t sc_end = test_deadline();
    for (;;) {
        CHECK(gb_scopes_progress(sc, 64) >= 0 && gb_services_progress(cfg_services) == 0);
        struct gb_scope_notice sn;
        while (gb_scopes_next(sc, &sn) > 0) {
        }
        struct gb_configured_status sc_st = {};
        CHECK(gb_scopes_status_by_id(sc, sc_lease.instance, &sc_st) == 0 && test_now() < sc_end);
        if (sc_st.closed) {
            CHECK(sc_st.error == -ENOENT && sc_st.error_source == bg->file.seed_source);
            break;
        }
        uint64_t wake = sc_end;
        CHECK(gb_services_wait_deadline(cfg_services, wake, &wake) == 0 &&
              gb_scopes_wait_deadline(sc, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(cfg_reactor, events, 32, wake, &count) == 0);
        for (size_t j = 0; j < count; ++j) {
            int hr = gb_scopes_dispatch(sc, &events[j]);
            if (hr == -ENOENT)
                hr = gb_event_dispatch(&events[j]);
            CHECK(hr == 0);
        }
    }
    CHECK(gb_scopes_release(&sc_lease) == 0 && gb_scopes_stop(sc) == 0);
    for (;;) {
        CHECK(gb_scopes_progress(sc, 64) >= 0 && gb_services_progress(cfg_services) == 0);
        struct gb_scope_notice sn;
        while (gb_scopes_next(sc, &sn) > 0) {
        }
        struct gb_scopes_status sst = {};
        CHECK(gb_scopes_status(sc, &sst) == 0 && test_now() < sc_end);
        if (sst.closed)
            break;
        uint64_t wake = sc_end;
        CHECK(gb_services_wait_deadline(cfg_services, wake, &wake) == 0 &&
              gb_scopes_wait_deadline(sc, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(cfg_reactor, events, 32, wake, &count) == 0);
        for (size_t j = 0; j < count; ++j) {
            int hr = gb_scopes_dispatch(sc, &events[j]);
            if (hr == -ENOENT)
                hr = gb_event_dispatch(&events[j]);
            CHECK(hr == 0);
        }
    }
    CHECK(gb_scopes_destroy(&sc) == 0);
    gb_declarations_destroy(&cfg_declarations[1]);

    CHECK(symlinkat("workspace.ext4", root, "guest/leaf_link.ext4") == 0);
    const struct {
        const char *cfg;
        int err;
        bool at_seed;
    } reject_cases[] = {
        {"path=\"guest/unseeded_missing.ext4\" chunk_bytes=4096 writable=#true", -ENOENT, false},
        {"path=\"guest/from_link.ext4\" chunk_bytes=4096 writable=#true "
         "seed=\"bundle:workspace/seed_link.ext4\"",
         -ELOOP, true},
        {"path=\"evil_guest/workspace.ext4\" chunk_bytes=4096 writable=#true "
         "seed=\"bundle:workspace/workspace.ext4\"",
         -ELOOP, false},
        {"path=\"guest/leaf_link.ext4\" chunk_bytes=4096 writable=#true "
         "seed=\"bundle:workspace/workspace.ext4\"",
         -ELOOP, false},
    };
    for (unsigned i = 0; i < sizeof(reject_cases) / sizeof(reject_cases[0]); ++i) {
        char rkdl[1024];
        CHECK(snprintf(rkdl, sizeof(rkdl),
                       "schema 1\n"
                       "provider p module=bundle:memory.wasm {\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"5ms\"\n"
                       "    limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
                       "    grants { disk kind=block { config %s } }\n"
                       "}\n"
                       "view main type=text text=ok\n"
                       "output view=main\n",
                       reject_cases[i].cfg) < (int)sizeof(rkdl));
        cfg_declarations[1] = cfg_prepare(rkdl);
        const struct gb_decl_grant *rg = gb_declarations_provider_grant(cfg_declarations[1], 0, 0);
        uint32_t expected_src =
            reject_cases[i].at_seed ? rg->file.seed_source : rg->file.path_source;
        opts.first_epoch = 800 + 20 * i;
        opts.deadline_ns = test_deadline();
        CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1],
                                  0, &opts) == 0);
        st = cfg_await(1, true);
        CHECK(st.error == reject_cases[i].err && st.error_source == expected_src);
        CHECK(gb_configured_destroy(&cfg_instances[1]) == 0);
        gb_declarations_destroy(&cfg_declarations[1]);
    }
    CHECK(fstatat(root, "real_dir/workspace.ext4", &gst, AT_SYMLINK_NOFOLLOW) < 0 &&
          errno == ENOENT);

    const char *scan_ok_kdl =
        "schema 1\n"
        "provider p module=bundle:memory.wasm {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config interval=\"5ms\"\n"
        "    limits memory_pages=64 input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
        "    grants {\n"
        "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
        "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
        "        disk kind=block { config path=\"guest/scan_seeded.ext4\" chunk_bytes=4096 "
        "writable=#true seed=\"bundle:workspace/dense.ext4\" }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main\n";
    cfg_declarations[1] = cfg_prepare(scan_ok_kdl);
    struct gb_file_scan *scan = nullptr;
    CHECK(gb_file_scan_start(&scan, cfg_reactor, 900, cfg_declarations[1], root, root, 2, 1 << 20,
                             UINT64_C(15'000'000'000), gb_test_preparer(), false) == 0);
    uint64_t scan_end = test_deadline();
    while (gb_file_scan_result(scan, nullptr) == 0) {
        CHECK(test_now() < scan_end && gb_file_scan_progress(scan) >= 0);
        if (gb_file_scan_result(scan, nullptr) == 0) {
            uint64_t wake = gb_file_scan_deadline(scan);
            cfg_turn(wake < scan_end ? wake : scan_end);
        }
    }
    CHECK(gb_file_scan_result(scan, nullptr) == 1);
    uint32_t stamp_count = 0;
    const struct gb_file_stamp *stamps = gb_file_scan_provider(scan, 0, &stamp_count);
    CHECK(stamps && stamp_count == 3 && !gb_file_comparable(&stamps[1]) &&
          gb_file_comparable(&stamps[2]));

    struct gb_configured_options scan_opts = opts;
    scan_opts.first_epoch = 910;
    scan_opts.deadline_ns = test_deadline();
    scan_opts.expected_files = stamps;
    scan_opts.expected_file_count = stamp_count;
    CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1], 0,
                              &scan_opts) == 0);
    CHECK(gb_file_scan_destroy(&scan) == 0);
    st = cfg_await(1, false);
    CHECK(st.initialized && !st.error);
    CHECK(fstatat(root, "guest/scan_seeded.ext4", &dst, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(dst.st_mode) && dst.st_size == dense_size &&
          (uint64_t)dst.st_blocks * 512ULL <= (128ULL << 10));
    CHECK(gb_configured_stop(cfg_instances[1]) == 0);
    st = cfg_await(1, true);
    CHECK(!st.error && gb_configured_destroy(&cfg_instances[1]) == 0);
    gb_declarations_destroy(&cfg_declarations[1]);

    cfg_declarations[1] = cfg_prepare(bad_seed_kdl);
    bg = gb_declarations_provider_grant(cfg_declarations[1], 0, 0);
    CHECK(gb_file_scan_start(&scan, cfg_reactor, 930, cfg_declarations[1], root, root, 2, 1 << 20,
                             UINT64_C(15'000'000'000), gb_test_preparer(), false) == 0);
    uint32_t scan_origin = GB_SCHEMA_NONE;
    int scan_res = 0;
    while ((scan_res = gb_file_scan_result(scan, &scan_origin)) == 0) {
        CHECK(test_now() < scan_end && gb_file_scan_progress(scan) >= 0);
        if ((scan_res = gb_file_scan_result(scan, &scan_origin)) == 0) {
            uint64_t wake = gb_file_scan_deadline(scan);
            cfg_turn(wake < scan_end ? wake : scan_end);
        }
    }
    CHECK(scan_res == -ENOENT && scan_origin == bg->file.seed_source);
    while (gb_file_scan_destroy(&scan) == -EBUSY) {
        CHECK(test_now() < scan_end && gb_file_scan_progress(scan) >= 0);
        cfg_turn(scan_end);
    }
    CHECK(scan == nullptr);
    gb_declarations_destroy(&cfg_declarations[1]);

    CHECK(unlinkat(root, "guest/scan_seeded.ext4", 0) == 0 &&
          unlinkat(root, "guest/leaf_link.ext4", 0) == 0 &&
          unlinkat(root, "guest/workspace.ext4", 0) == 0 &&
          unlinkat(root, "guest", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "nested/sub/dense.ext4", 0) == 0 &&
          unlinkat(root, "nested/sub", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "nested", AT_REMOVEDIR) == 0 && unlinkat(root, "evil_guest", 0) == 0 &&
          unlinkat(root, "real_dir", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "workspace/seed_link.ext4", 0) == 0 &&
          unlinkat(root, "workspace/dense.ext4", 0) == 0 &&
          unlinkat(root, "workspace/workspace.ext4", 0) == 0 &&
          unlinkat(root, "workspace", AT_REMOVEDIR) == 0);
}

static bool find_endpoint_grant(struct gb_services *svc, uint64_t owner, uint64_t expected_source,
                                struct gb_service_grant *out)
{
    for (uint64_t gen = 1; gen < 64; ++gen) {
        for (uint32_t idx = 0; idx < 64; ++idx) {
            gb_capability cap = (gen << 32) | idx;
            struct gb_service_grant g = {};
            if (gb_services_describe(svc, owner, cap, &g) == 0 && g.kind == GB_CAP_ENDPOINT &&
                g.source == expected_source) {
                *out = g;
                return true;
            }
        }
    }
    return false;
}

static void test_bus_grant_defaults(const char *root_path, int root, int cache,
                                    const char *compiler, const char *worker, const char *preparer)
{
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    int slen = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/bus.sock", root_path);
    CHECK(slen > 0 && (size_t)slen < sizeof(sun.sun_path));
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(lfd >= 0 && bind(lfd, (const struct sockaddr *)&sun, sizeof(sun)) == 0 &&
          listen(lfd, 4) == 0);

    struct gb_services *bus_svc = nullptr;
    CHECK(gb_services_create(&bus_svc, cfg_reactor) == 0);
    struct gb_services *saved_services = cfg_services;
    cfg_services = bus_svc;

    struct gb_epoch_allocator bus_epochs;
    gb_epoch_init(&bus_epochs, 1200);

    struct gb_configured_options opts = {.compiler = compiler,
                                         .worker = worker,
                                         .preparer = preparer,
                                         .epochs = &bus_epochs,
                                         .config_directory = root,
                                         .bundle_directory = root,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .allocation_budget = 2u << 20};

    const char *tray_budget_kdl =
        "schema 1\n"
        "provider p module=bundle:memory.wasm {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config interval=\"5ms\"\n"
        "    limits input_bytes=\"1MiB\" output_bytes=\"64KiB\"\n"
        "    grants {\n"
        "        bus kind=bus { config path=bus.sock menus=#true }\n"
        "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
        "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main\n";
    cfg_declarations[1] = cfg_prepare(tray_budget_kdl);
    const struct gb_decl_provider_plan *plan =
        gb_declarations_provider_plan(cfg_declarations[1], 0);
    const struct gb_decl_grant *bus_decl =
        gb_declarations_provider_grant(cfg_declarations[1], 0, 0);
    CHECK(plan && bus_decl && bus_decl->kind == GB_GRANT_BUS);

    uint64_t ep = 0;
    CHECK(gb_epoch_reserve(&bus_epochs, 8, &ep) == 0);
    opts.first_epoch = ep;
    opts.deadline_ns = test_deadline();
    opts.service_budget = plan->service_bytes + (2u << 20) - 1;
    CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1], 0,
                              &opts) == 0);
    struct gb_configured_status st = cfg_await(1, true);
    CHECK(st.error == -ENOSPC && st.error_source == bus_decl->source);
    CHECK(gb_configured_destroy(&cfg_instances[1]) == 0);
    gb_declarations_destroy(&cfg_declarations[1]);

    const struct {
        const char *limits;
        const char *bus_cfg;
        uint32_t expected_receive;
    } cases[] = {
        {"", "path=bus.sock menus=#true", 256u << 10},
        {"limits input_bytes=\"1MiB\" output_bytes=\"64KiB\"\n", "path=bus.sock menus=#true",
         256u << 10},
        {"limits input_bytes=\"256KiB\" output_bytes=\"64KiB\"\n", "path=bus.sock menus=#true",
         128u << 10},
        {"limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n", "path=bus.sock menus=#true",
         32u << 10},
        {"limits input_bytes=\"20KiB\" output_bytes=\"64KiB\"\n", "path=bus.sock menus=#true",
         16u << 10},
        {"limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n",
         "path=bus.sock receive_bytes=\"48KiB\"", 48u << 10},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        char ckdl[1024];
        CHECK(snprintf(ckdl, sizeof(ckdl),
                       "schema 1\n"
                       "provider p module=bundle:memory.wasm { %s\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"5ms\"\n"
                       "    grants {\n"
                       "        bus kind=bus { config %s }\n"
                       "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
                       "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
                       "    }\n"
                       "}\n"
                       "view main type=text text=ok\n"
                       "output view=main\n",
                       cases[i].limits, cases[i].bus_cfg) < (int)sizeof(ckdl));
        cfg_declarations[1] = cfg_prepare(ckdl);
        plan = gb_declarations_provider_plan(cfg_declarations[1], 0);
        CHECK(gb_epoch_reserve(&bus_epochs, 8, &ep) == 0);
        opts.first_epoch = ep;
        opts.deadline_ns = test_deadline();
        opts.service_budget = plan->service_bytes + (2u << 20);
        CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1],
                                  0, &opts) == 0);
        st = cfg_await(1, false);
        CHECK(st.initialized && !st.error);
        struct gb_service_grant desc = {};
        CHECK(find_endpoint_grant(cfg_services, st.provider_epoch, ep + 4, &desc));
        CHECK(desc.limit == 4 && desc.result_limit == cases[i].expected_receive);
        CHECK(gb_configured_stop(cfg_instances[1]) == 0);
        st = cfg_await(1, true);
        CHECK(!st.error && gb_configured_destroy(&cfg_instances[1]) == 0);
        gb_declarations_destroy(&cfg_declarations[1]);
    }

    const char *explicit_oversize_kdl =
        "schema 1\n"
        "provider p module=bundle:memory.wasm {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config interval=\"5ms\"\n"
        "    limits input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
        "    grants {\n"
        "        bus kind=bus { config path=bus.sock receive_bytes=\"256KiB\" }\n"
        "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
        "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
        "    }\n"
        "}\n"
        "view main type=text text=ok\n"
        "output view=main\n";
    struct gb_schema_error serr = {};
    int bad_fd = -1;
    CHECK(gb_declarations_prepare_file(&bad_fd,
                                       (struct gb_bytes){(const uint8_t *)explicit_oversize_kdl,
                                                         (uint32_t)strlen(explicit_oversize_kdl)},
                                       1 << 24, &serr) == -EMSGSIZE &&
          bad_fd < 0);

    cfg_services = saved_services;
    CHECK(gb_services_destroy(&bus_svc) == 0 && close(lfd) == 0 &&
          unlinkat(root, "bus.sock", 0) == 0);
}

static int bind_unix_listener(const char *sock_path)
{
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    int slen = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);
    CHECK(slen > 0 && (size_t)slen < sizeof(sun.sun_path));
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(lfd >= 0 && bind(lfd, (const struct sockaddr *)&sun, sizeof(sun)) == 0 &&
          listen(lfd, 4) == 0);
    return lfd;
}

static void save_env(const char *key, char **out)
{
    const char *v = getenv(key);
    *out = v ? strdup(v) : nullptr;
    if (v)
        CHECK(*out != nullptr);
}

static void restore_env(const char *key, char *saved)
{
    if (saved) {
        CHECK(setenv(key, saved, 1) == 0);
        free(saved);
    } else {
        CHECK(unsetenv(key) == 0);
    }
}

static void pump_until_cap_event(struct gb_services *svc, uint64_t owner, gb_capability target_cap,
                                 uint64_t end, struct gb_service_result *out)
{
    for (;;) {
        CHECK(gb_configured_progress(cfg_instances[1]) == 0 && gb_services_progress(svc) == 0);
        struct gb_service_result ev = {};
        int got = gb_services_next(svc, &ev);
        CHECK(got >= 0);
        if (got) {
            if (ev.owner == owner && ev.capability == target_cap) {
                *out = ev;
                return;
            }
            int r = gb_configured_deliver(cfg_instances[1], &ev);
            CHECK(r == 0 || r == -EAGAIN);
            if (r == -EAGAIN)
                CHECK(gb_services_defer(svc, ev.owner, ev.capability, ev.operation) == 0);
            continue;
        }
        CHECK(test_now() < end);
        uint64_t wake = end;
        CHECK(gb_services_wait_deadline(svc, wake, &wake) == 0 &&
              gb_configured_wait_deadline(cfg_instances[1], wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(cfg_reactor, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void verify_stream_dials_listener(struct gb_services *svc, uint64_t owner,
                                         uint64_t expected_source, int expected_lfd,
                                         uint8_t expected_tag)
{
    struct gb_service_grant desc = {};
    CHECK(find_endpoint_grant(svc, owner, expected_source, &desc));
    CHECK(gb_services_stream_open(svc, owner, desc.capability, 1) == 0);

    uint64_t end = test_deadline();
    struct gb_service_result ev = {};
    pump_until_cap_event(svc, owner, desc.capability, end, &ev);
    CHECK(ev.status == 0 && ev.bytes.length >= 24);
    gb_capability ctrl_cap = 0, read_cap = 0;
    memcpy(&ctrl_cap, ev.bytes.data, 8);
    memcpy(&read_cap, ev.bytes.data + 8, 8);
    CHECK(gb_services_ack(svc, owner, ev.capability, ev.operation) == 0);

    int peer = accept4(expected_lfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(peer >= 0 && send(peer, &expected_tag, 1, MSG_NOSIGNAL) == 1 && close(peer) == 0);

    CHECK(gb_services_stream_read(svc, owner, read_cap, 1) == 0);
    pump_until_cap_event(svc, owner, read_cap, end, &ev);
    CHECK(ev.status == 0 && ev.bytes.length == 1 && ev.bytes.data[0] == expected_tag);
    CHECK(gb_services_ack(svc, owner, ev.capability, ev.operation) == 0);

    CHECK(gb_services_stream_close(svc, owner, ctrl_cap, 1) == 0);
    pump_until_cap_event(svc, owner, ctrl_cap, end, &ev);
    CHECK(ev.status == 0);
    CHECK(gb_services_ack(svc, owner, ev.capability, ev.operation) == 0);
}

static void test_mpd_unix_stream_grants(const char *root_path, int root, int cache,
                                        const char *compiler, const char *worker,
                                        const char *preparer)
{
    CHECK(mkdirat(root, "rt", 0700) == 0 && mkdirat(root, "xdg", 0700) == 0 &&
          mkdirat(root, "xdg/mpd", 0700) == 0 && mkdirat(root, "home", 0700) == 0 &&
          mkdirat(root, "home/.config", 0700) == 0 &&
          mkdirat(root, "home/.config/mpd", 0700) == 0 && mkdirat(root, "home/.mpd", 0700) == 0 &&
          mkdirat(root, "home_dotmpd", 0700) == 0 && mkdirat(root, "home_dotmpd/.mpd", 0700) == 0);

    char rt_dir[256], xdg_dir[256], home_dir[256], home2_dir[256];
    char xdg_sock[256], home_cfg_sock[256], home_dot_sock[256], home2_dot_sock[256], rel_sock[256];
    CHECK(snprintf(rt_dir, sizeof(rt_dir), "%s/rt", root_path) < (int)sizeof(rt_dir) &&
          snprintf(xdg_dir, sizeof(xdg_dir), "%s/xdg", root_path) < (int)sizeof(xdg_dir) &&
          snprintf(home_dir, sizeof(home_dir), "%s/home", root_path) < (int)sizeof(home_dir) &&
          snprintf(home2_dir, sizeof(home2_dir), "%s/home_dotmpd", root_path) <
              (int)sizeof(home2_dir) &&
          snprintf(xdg_sock, sizeof(xdg_sock), "%s/mpd/socket", xdg_dir) < (int)sizeof(xdg_sock) &&
          snprintf(home_cfg_sock, sizeof(home_cfg_sock), "%s/.config/mpd/socket", home_dir) <
              (int)sizeof(home_cfg_sock) &&
          snprintf(home_dot_sock, sizeof(home_dot_sock), "%s/.mpd/socket", home_dir) <
              (int)sizeof(home_dot_sock) &&
          snprintf(home2_dot_sock, sizeof(home2_dot_sock), "%s/.mpd/socket", home2_dir) <
              (int)sizeof(home2_dot_sock) &&
          snprintf(rel_sock, sizeof(rel_sock), "%s/rel_mpd.sock", root_path) <
              (int)sizeof(rel_sock));

    int lfd_xdg = bind_unix_listener(xdg_sock);
    int lfd_home_cfg = bind_unix_listener(home_cfg_sock);
    int lfd_home_dot = bind_unix_listener(home_dot_sock);
    int lfd_home2_dot = bind_unix_listener(home2_dot_sock);
    int lfd_rel = bind_unix_listener(rel_sock);

    char *saved_mpd_host = nullptr, *saved_mpd_port = nullptr, *saved_xdg_rt = nullptr,
         *saved_xdg_cfg = nullptr, *saved_home = nullptr;
    save_env("MPD_HOST", &saved_mpd_host);
    save_env("MPD_PORT", &saved_mpd_port);
    save_env("XDG_RUNTIME_DIR", &saved_xdg_rt);
    save_env("XDG_CONFIG_HOME", &saved_xdg_cfg);
    save_env("HOME", &saved_home);

    CHECK(unsetenv("MPD_HOST") == 0 && unsetenv("MPD_PORT") == 0 &&
          setenv("XDG_RUNTIME_DIR", rt_dir, 1) == 0);

    struct gb_services *stream_svc = nullptr;
    CHECK(gb_services_create(&stream_svc, cfg_reactor) == 0);
    struct gb_services *saved_services = cfg_services;
    cfg_services = stream_svc;

    struct gb_epoch_allocator stream_epochs;
    gb_epoch_init(&stream_epochs, 1600);

    struct gb_configured_options opts = {.compiler = compiler,
                                         .worker = worker,
                                         .preparer = preparer,
                                         .epochs = &stream_epochs,
                                         .config_directory = root,
                                         .bundle_directory = root,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .allocation_budget = 2u << 20,
                                         .service_budget = 8u << 20};

    char host_no_port[384], host_with_port[384];
    CHECK(snprintf(host_no_port, sizeof(host_no_port), "host=\"%s\" connections=3", home_cfg_sock) <
              (int)sizeof(host_no_port) &&
          snprintf(host_with_port, sizeof(host_with_port), "host=\"%s\" port=6600 connections=3",
                   home_cfg_sock) < (int)sizeof(host_with_port));

    const struct {
        const char *home_val;
        const char *xdg_cfg_val;
        const char *stream_cfg;
        int expected_lfd;
        uint8_t tag;
    } cases[] = {
        {home_dir, xdg_dir, "connections=3", lfd_xdg, 'X'},
        {home_dir, nullptr, "connections=3", lfd_home_cfg, 'C'},
        {home2_dir, nullptr, "connections=3", lfd_home2_dot, 'M'},
        {home_dir, nullptr, "path=\"~/.config/mpd/socket\" connections=3", lfd_home_cfg, 'P'},
        {home_dir, nullptr, "socket=\"~/.config/mpd/socket\" connections=3", lfd_home_cfg, 'S'},
        {home_dir, nullptr, "socket=rel_mpd.sock connections=3", lfd_rel, 'R'},
        {home_dir, nullptr, host_no_port, lfd_home_cfg, 'H'},
        {home_dir, nullptr, host_with_port, lfd_home_cfg, 'Q'},
        {home_dir, nullptr, "host=\"~/.config/mpd/socket\" port=6600 connections=3", lfd_home_cfg,
         'T'},
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CHECK(setenv("HOME", cases[i].home_val, 1) == 0);
        if (cases[i].xdg_cfg_val)
            CHECK(setenv("XDG_CONFIG_HOME", cases[i].xdg_cfg_val, 1) == 0);
        else
            CHECK(unsetenv("XDG_CONFIG_HOME") == 0);

        char st_kdl[1024];
        CHECK(snprintf(st_kdl, sizeof(st_kdl),
                       "schema 1\n"
                       "provider p module=bundle:memory.wasm {\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"5ms\"\n"
                       "    grants {\n"
                       "        mpd kind=stream { config %s }\n"
                       "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
                       "        stats kind=snapshot { config path=meminfo max_bytes=\"4KiB\" }\n"
                       "    }\n"
                       "}\n"
                       "view main type=text text=ok\n"
                       "output view=main\n",
                       cases[i].stream_cfg) < (int)sizeof(st_kdl));
        cfg_declarations[1] = cfg_prepare(st_kdl);
        uint64_t ep = 0;
        CHECK(gb_epoch_reserve(&stream_epochs, 8, &ep) == 0);
        opts.first_epoch = ep;
        opts.deadline_ns = test_deadline();
        CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1],
                                  0, &opts) == 0);
        struct gb_configured_status st = cfg_await(1, false);
        CHECK(st.initialized && !st.error);
        verify_stream_dials_listener(cfg_services, st.provider_epoch, ep + 4, cases[i].expected_lfd,
                                     cases[i].tag);
        CHECK(gb_configured_stop(cfg_instances[1]) == 0);
        st = cfg_await(1, true);
        CHECK(!st.error && gb_configured_destroy(&cfg_instances[1]) == 0);
        gb_declarations_destroy(&cfg_declarations[1]);
    }

    cfg_services = saved_services;
    restore_env("MPD_HOST", saved_mpd_host);
    restore_env("MPD_PORT", saved_mpd_port);
    restore_env("XDG_RUNTIME_DIR", saved_xdg_rt);
    restore_env("XDG_CONFIG_HOME", saved_xdg_cfg);
    restore_env("HOME", saved_home);

    CHECK(gb_services_destroy(&stream_svc) == 0 && close(lfd_xdg) == 0 &&
          close(lfd_home_cfg) == 0 && close(lfd_home_dot) == 0 && close(lfd_home2_dot) == 0 &&
          close(lfd_rel) == 0 && unlinkat(root, "xdg/mpd/socket", 0) == 0 &&
          unlinkat(root, "xdg/mpd", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "xdg", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home/.config/mpd/socket", 0) == 0 &&
          unlinkat(root, "home/.config/mpd", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home/.config", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home/.mpd/socket", 0) == 0 &&
          unlinkat(root, "home/.mpd", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home_dotmpd/.mpd/socket", 0) == 0 &&
          unlinkat(root, "home_dotmpd/.mpd", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "home_dotmpd", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "rt", AT_REMOVEDIR) == 0 && unlinkat(root, "rel_mpd.sock", 0) == 0);
}

static void run_configured_main(void)
{
    char compiler[PATH_MAX], worker[PATH_MAX], preparer[PATH_MAX], mem_wasm[PATH_MAX];
    gb_test_build_path(compiler, sizeof(compiler), "libexec/gaybar-compiler");
    gb_test_build_path(worker, sizeof(worker), "gaybar-worker");
    gb_test_build_path(preparer, sizeof(preparer), "libexec/gaybar-prepare");
    gb_test_build_path(mem_wasm, sizeof(mem_wasm), "libexec/modules/memory.wasm");

    unsigned before = cs_descriptors();
    char path[] = "/tmp/gaybar-configured-XXXXXX";
    CHECK(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    gb_test_copy_fd_into(root, "memory.wasm", mem_wasm, 0600);
    CHECK(mkfifoat(root, "fifo", 0600) == 0);
    int cache = gb_test_open_seeded_cache(root, "cache");
    int mem = openat(root, "meminfo", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(cache >= 0 && mem >= 0 &&
          dprintf(mem, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n") > 0 && close(mem) == 0);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&cfg_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&cfg_services, cfg_reactor) == 0);
    struct gb_configured_options options = {.compiler = compiler,
                                            .worker = worker,
                                            .preparer = preparer,
                                            .config_directory = root,
                                            .bundle_directory = root,
                                            .cache_directory = cache,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 20,
                                            .first_epoch = 10,
                                            .deadline_ns = test_deadline()};
    cfg_declarations[0] = cfg_compile(0);
    CHECK(gb_configured_start(&cfg_instances[0], cfg_reactor, cfg_services, cfg_declarations[0], 0,
                              &options) == 0);
    struct gb_configured_status good = cfg_await(0, false);
    CHECK(good.initialized && !good.error && !good.closing);
    struct gb_model *held = cfg_await_model();
    cfg_used(held);
    for (unsigned mode = 1; mode <= 9; ++mode) {
        cfg_declarations[1] = cfg_compile(mode > 5 ? 0 : mode);
        options.first_epoch = 100 + 10 * mode;
        options.deadline_ns = test_deadline();
        if (mode == 8)
            options.deadline_ns = test_now() - 1;
        CHECK(gb_configured_start(&cfg_instances[1], cfg_reactor, cfg_services, cfg_declarations[1],
                                  0, &options) == 0);
        gb_capability replacement = 0;
        if (mode == 9) {
            struct gb_configured_status started = cfg_await(1, false);
            CHECK(started.initialized && !started.error &&
                  gb_services_revoke_owner(cfg_services, started.provider_epoch) == 0 &&
                  gb_services_grant_timer(cfg_services, started.provider_epoch, 0, &replacement) ==
                      0);
            struct gb_service_result foreign = {.owner = started.provider_epoch,
                                                .capability = replacement,
                                                .kind = GB_CAP_TIMER,
                                                .operation = 1};
            CHECK(gb_configured_deliver(cfg_instances[1], &foreign) == -EPERM);
        }
        if (mode == 7)
            CHECK(gb_configured_progress(cfg_instances[1]) == 0 &&
                  gb_reactor_flush(cfg_reactor) >= 0);
        if (mode == 6 || mode == 7)
            CHECK(gb_configured_stop(cfg_instances[1]) == 0);
        struct gb_configured_status failed = cfg_await(1, true);
        if (mode <= 5) {
            int expected[] = {0, -ENOENT, -EPERM, -EOPNOTSUPP, -EPERM, -ECANCELED};
            if (failed.error != expected[mode])
                fprintf(stderr, "mode %u error %d expected %d\n", mode, failed.error,
                        expected[mode]);
            CHECK(failed.error == expected[mode]);
            if (mode == 5) {
                struct gb_wasm_error detail;
                CHECK(gb_configured_diagnostic(cfg_instances[1], &detail) == 0 &&
                      detail.stage == GB_WASM_INVOKE && detail.guest_status == -EINVAL &&
                      detail.error == -ECANCELED && detail.detail[0]);
            }
        } else if (mode == 8)
            CHECK(failed.error == -ETIMEDOUT);
        else if (mode == 9) {
            struct gb_service_grant grant;
            CHECK(failed.error == -ESHUTDOWN &&
                  gb_services_describe(cfg_services, failed.provider_epoch, replacement, &grant) ==
                      0 &&
                  gb_services_revoke(cfg_services, failed.provider_epoch, replacement) == 0);
        } else
            CHECK(!failed.error);
        CHECK(gb_configured_destroy(&cfg_instances[1]) == 0);
        gb_declarations_destroy(&cfg_declarations[1]);
        CHECK(gb_configured_status(cfg_instances[0], &good) == 0 && good.initialized &&
              !good.closing && !good.error);
        struct gb_model *current = cfg_await_model();
        cfg_used(current);
        gb_model_release(current);
        cfg_used(held);
    }
    CHECK(gb_configured_stop(cfg_instances[0]) == 0);
    good = cfg_await(0, true);
    CHECK(!good.error);
    CHECK(gb_configured_destroy(&cfg_instances[0]) == 0);
    gb_declarations_destroy(&cfg_declarations[0]);
    cfg_used(held);
    test_seeded_block_provisioning(root, cache, compiler, worker, preparer);
    test_bus_grant_defaults(path, root, cache, compiler, worker, preparer);
    test_mpd_unix_stream_grants(path, root, cache, compiler, worker, preparer);
    gb_model_release(held);
    CHECK(gb_services_destroy(&cfg_services) == 0 && gb_reactor_destroy(&cfg_reactor) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && unlinkat(root, "cache", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "memory.wasm", 0) == 0 && unlinkat(root, "meminfo", 0) == 0 &&
          unlinkat(root, "fifo", 0) == 0 && close(root) == 0 && rmdir(path) == 0 &&
          cs_descriptors() == before);
    puts("configured providers: async filesystem admission, scoped paths/options/imports, real AOT "
         "startup, failed candidates preserve running models, preflight/in-flight stops and exact "
         "grant retirement passed");
}

/* ========================================================================== *
 * 2. configured_fault_test                                                   *
 * ========================================================================== */

static void cf_drain(struct gb_reactor *r, struct gb_services *s, struct gb_configured_module **m)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(gb_configured_progress(*m) == 0 && gb_services_progress(s) == 0 && test_now() < end);
        struct gb_service_result result;
        while (gb_services_next(s, &result) == 1)
            CHECK(gb_configured_deliver(*m, &result) == 0);
        struct gb_configured_status status;
        CHECK(gb_configured_status(*m, &status) == 0);
        if (status.closed)
            break;
        struct gb_io_event events[16];
        size_t n;
        CHECK(gb_reactor_poll(r, events, 16, 0, &n) == 0);
        for (size_t i = 0; i < n; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(gb_configured_destroy(m) == 0 && !*m);
}

static void run_configured_fault(void)
{
    cf_fail_allocation = false;
    cf_dup_calls = cf_fail_dup = cf_cancel_calls = cf_cancel_failures = cf_retire_calls = 0;
    g_cs_wrap_mode = CS_WRAP_CONFIGURED_FAULT;

    cf_synthetic_retirement = true;
    cf_fake_now = 1000;
    struct gb_configured_module canceled = {.owner = gb_configured__owner_cookie(),
                                            .reactor = (void *)&cf_retire_calls,
                                            .options = {.first_epoch = 17},
                                            .ready_head = NO_JOB,
                                            .ready_tail = NO_JOB,
                                            .status = {.closing = true}};
    struct file_job job = {.parent = &canceled,
                           .index = 0,
                           .phase = FILE_OPEN,
                           .io = 11,
                           .cancel = 12,
                           .cancel_sent = true,
                           .fd = -1};
    canceled.jobs = &job;
    struct gb_io_event completion = {.context = &job, .owner = 18, .ticket = 12, .result = -ENOMEM};
    CHECK(gb_configured__file_event(&job, &completion) == -EPROTO && !cf_retire_calls &&
          job.cancel_sent);
    completion.owner = 17;
    completion.context = &canceled;
    CHECK(gb_configured__file_event(&job, &completion) == -EPROTO && !cf_retire_calls &&
          job.cancel_sent);
    completion.context = &job;
    CHECK(!gb_configured__file_event(&job, &completion) && cf_retire_calls == 1 && !job.cancel &&
          !job.cancel_sent && job.io == 11 && canceled.retry_at > cf_fake_now &&
          canceled.ready_head == 0);
    job.io = 21;
    job.cancel = 22;
    job.cancel_sent = true;
    CHECK(gb_configured__file_event(&job, &completion) == -ESTALE && cf_retire_calls == 1 &&
          job.cancel == 22 && job.io == 21);
    cf_synthetic_retirement = false;

    const struct gb_bytes source =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=\"/dev/null\" { grants { stats kind=snapshot { config "
                         "path=file max_bytes=16 } } }\n"
                         "view main type=text text=\"\"\n"
                         "output view=main\n");
    struct gb_schema_error error;
    int image;
    CHECK(gb_declarations_prepare_file(&image, source, 1 << 20, &error) == 0);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, image, 1 << 20) == 0 && close(image) == 0);
    int directory = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0);
    unsigned before = cs_descriptors();
    struct gb_reactor *r;
    struct gb_services *s;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0 && gb_services_create(&s, r) == 0);
    struct gb_configured_options options = {.compiler = "/unused",
                                            .worker = "/unused",
                                            .preparer = "/unused",
                                            .config_directory = directory,
                                            .bundle_directory = directory,
                                            .cache_directory = directory,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 20,
                                            .first_epoch = 1,
                                            .deadline_ns = test_deadline()};
    cf_fake_now = test_now();
    struct gb_configured_module *m;
    cf_fail_allocation = true;
    CHECK(gb_configured_start(&m, r, s, d, 0, &options) == -ENOMEM && !m);
    cf_fail_allocation = false;
    for (unsigned failure = 1; failure <= 3; ++failure) {
        cf_dup_calls = 0;
        cf_fail_dup = failure;
        options.first_epoch += 10;
        CHECK(gb_configured_start(&m, r, s, d, 0, &options) == -EMFILE && m &&
              gb_configured_destroy(&m) == -EBUSY);
        cf_drain(r, s, &m);
    }
    cf_fail_dup = 0;
    options.first_epoch += 10;
    CHECK(gb_configured_start(&m, r, s, d, 0, &options) == 0 && gb_configured_progress(m) == 0 &&
          m->busy_files == 2);
    CHECK(gb_configured_stop(m) == 0);
    cf_cancel_calls = 0;
    cf_cancel_failures = 8;
    for (unsigned failure = 0; failure < 8; ++failure) {
        CHECK(gb_configured_progress(m) == 0 && cf_cancel_calls == failure + 1 &&
              !m->status.closed && m->retry_at > cf_fake_now && m->retry_delay <= 64'000'000);
        uint64_t wake;
        CHECK(gb_configured_wait_deadline(m, UINT64_MAX, &wake) == 0 && wake == m->retry_at &&
              !m->status.runnable);
        for (unsigned i = 0; i < 20; ++i)
            CHECK(gb_configured_progress(m) == 0 && cf_cancel_calls == failure + 1);
        cf_fake_now = m->retry_at;
    }
    CHECK(m->retry_delay == 64'000'000);
    cf_drain(r, s, &m);

    char *many = nullptr;
    size_t length;
    FILE *text = open_memstream(&many, &length);
    CHECK(text);
    fputs("schema 1\n"
          "provider p module=\"/dev/null\" { grants {\n",
          text);
    for (unsigned i = 0; i < 70; ++i)
        fprintf(text, "t%04u kind=timer\n", i);
    fputs("}}\nview main type=text text=\"\"\noutput view=main\n", text);
    CHECK(fclose(text) == 0 && length <= UINT32_MAX);
    struct gb_declarations *timers;
    CHECK(gb_declarations_prepare_file(&image,
                                       (struct gb_bytes){(const uint8_t *)many, (uint32_t)length},
                                       1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&timers, image, 1 << 20) == 0 && close(image) == 0);
    free(many);
    cf_fake_now = test_now();
    options.first_epoch += 10;
    options.deadline_ns = test_deadline();
    CHECK(gb_configured_start(&m, r, s, timers, 0, &options) == 0 &&
          gb_configured_progress(m) == 0 && gb_configured_progress(m) == 0 && m->module_issued &&
          m->next_grant > 0 && m->next_grant < m->plan->grant_count && m->free_head == NO_JOB &&
          m->status.runnable);
    uint64_t wake;
    CHECK(gb_configured_wait_deadline(m, UINT64_MAX, &wake) == 0 && wake == 0 &&
          gb_configured_stop(m) == 0);
    cf_drain(r, s, &m);
    gb_declarations_destroy(&timers);
    CHECK(gb_services_destroy(&s) == 0 && gb_reactor_destroy(&r) == 0 &&
          cs_descriptors() == before && close(directory) == 0);
    gb_declarations_destroy(&d);
    g_cs_wrap_mode = CS_WRAP_NONE;
    puts("configured admission faults: allocation and all descriptor-duplication failures unwind; "
         "cancellation pressure retains leases with bounded backoff and no busy spin");
}

/* ========================================================================== *
 * 3. configured_stream_test                                                  *
 * ========================================================================== */

static struct gb_reactor *cstr_reactor;
static struct gb_services *cstr_services;
static struct gb_epoch_allocator cstr_epochs;

static uint64_t cstr_column(struct gb_model *m, const char *name)
{
    uint32_t id;
    struct gb_model_value v;
    CHECK(!gb_model_find_column(m, (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)},
                                &id) &&
          !gb_model_get(m, 0, id, &v) && v.present);
    return v.integer;
}

static int cstr_unix_server(int directory)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int n = snprintf(a.sun_path, sizeof(a.sun_path), "/proc/self/fd/%d/server", directory);
    CHECK(fd >= 0 && n > 0 && (size_t)n < sizeof(a.sun_path) &&
          !bind(fd, (void *)&a,
                (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1)) &&
          !listen(fd, 8));
    return fd;
}

static int cstr_tcp_server(int family, uint16_t *port)
{
    int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), yes = 1;
    CHECK(fd >= 0);
    if (family == AF_INET6) {
        struct sockaddr_in6 a = {
            .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT, .sin6_port = htons(*port)};
        CHECK(!setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)) &&
              !bind(fd, (void *)&a, sizeof(a)));
        socklen_t n = sizeof(a);
        CHECK(!getsockname(fd, (void *)&a, &n));
        *port = ntohs(a.sin6_port);
    } else {
        struct sockaddr_in a = {.sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                                .sin_port = htons(*port)};
        CHECK(!bind(fd, (void *)&a, sizeof(a)));
    }
    CHECK(!listen(fd, 8));
    return fd;
}

static void cstr_run_case(const char *compiler, const char *worker, const char *preparer,
                          const char *resolver, const char *endpoint_wasm, bool tcp,
                          bool early_stop, uint32_t credits)
{
    char directory[] = "/tmp/gaybar-configured-stream-XXXXXX";
    CHECK(mkdtemp(directory));
    int root = open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");
    uint16_t port = 0;
    int servers[2] = {-1, -1}, replacement = -1;
    if (tcp) {
        servers[0] = cstr_tcp_server(AF_INET6, &port);
        servers[1] = cstr_tcp_server(AF_INET, &port);
    } else
        servers[0] = cstr_unix_server(root);
    char target[256], source[4096];
    if (tcp)
        CHECK(snprintf(target, sizeof(target), "host=localhost port=%u", port) > 0);
    else
        strcpy(target, "path=server");
    char *module_path = realpath(endpoint_wasm, nullptr);
    CHECK(module_path);
    int n = snprintf(
        source, sizeof(source),
        "schema 1\n"
        "provider p module=\"%s\" {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    limits memory_pages=64 pending_events=%u call_timeout=\"5s\"\n"
        "    grants {\n"
        "        network kind=stream { config %s receive_bytes=\"1B\" }\n"
        "        foreign kind=stream { config path=absent-unrelated receive_bytes=\"1B\" }\n"
        "    }\n"
        "}\n"
        "view main type=text text=\"endpoint probe\"\n"
        "output view=main\n",
        module_path, credits, target);
    free(module_path);
    CHECK(n > 0 && (size_t)n < sizeof(source));
    struct gb_schema_error error;
    int image;
    CHECK(!gb_declarations_prepare_file(&image, (struct gb_bytes){(uint8_t *)source, (uint32_t)n},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, image, 1 << 24) && !close(image));
    uint64_t first;
    CHECK(!gb_epoch_reserve(&cstr_epochs, 6, &first));
    struct gb_configured_options options = {.compiler = compiler,
                                            .worker = worker,
                                            .preparer = preparer,
                                            .resolver = resolver,
                                            .epochs = &cstr_epochs,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = cache,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 25,
                                            .first_epoch = first,
                                            .deadline_ns = test_now() + 15'000'000'000};
    struct gb_configured_module *module;
    CHECK(!gb_configured_start(&module, cstr_reactor, cstr_services, declarations, 0, &options));
    int peers[2] = {-1, -1};
    unsigned accepted = 0, selected = 0;
    bool go = false, seen_a = false, seen_b = false, stopping = false;
    uint64_t resolver_epochs = 0, end = test_now() + 30'000'000'000;
    struct gb_model *held = nullptr;
    for (;;) {
        CHECK(test_now() < end && !gb_configured_progress(module) &&
              !gb_services_progress(cstr_services));
        struct gb_service_result event;
        int got;
        while ((got = gb_services_next(cstr_services, &event)) > 0) {
            int r = gb_configured_deliver(module, &event);
            CHECK(!r || r == -EAGAIN);
            if (r) {
                CHECK(!gb_services_defer(cstr_services, event.owner, event.capability,
                                         event.operation));
                break;
            }
        }
        CHECK(got >= 0);
        for (unsigned server = 0; server < 2; ++server) {
            if (servers[server] < 0)
                continue;
            int peer = accept4(servers[server], nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            CHECK(peer >= 0 || errno == EAGAIN);
            if (peer >= 0) {
                CHECK(accepted < 2);
                if (!accepted) {
                    selected = server;
                    resolver_epochs = atomic_load(&cstr_epochs.next);
                } else
                    CHECK(server == selected && atomic_load(&cstr_epochs.next) == resolver_epochs);
                peers[accepted++] = peer;
            }
        }
        if (replacement >= 0) {
            CHECK(accept4(replacement, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC) < 0 &&
                  errno == EAGAIN);
        }
        for (unsigned i = 0; i < accepted; ++i) {
            char bytes[8];
            ssize_t count = recv(peers[i], bytes, sizeof(bytes), 0);
            CHECK(count >= 0 || errno == EAGAIN);
            for (ssize_t at = 0; at < count; ++at) {
                if (!i && bytes[at] == 'R') {
                    CHECK(!go);
                    if (!tcp) {
                        CHECK(!unlinkat(root, "server", 0));
                        replacement = cstr_unix_server(root);
                    }
                    if (early_stop) {
                        CHECK(!gb_configured_stop(module));
                        stopping = true;
                    } else
                        CHECK(send(peers[0], "GO", 2, MSG_NOSIGNAL) == 2);
                    go = true;
                } else if (!i && bytes[at] == 'A') {
                    CHECK(!seen_a);
                    seen_a = true;
                } else if (i == 1 && bytes[at] == 'B') {
                    CHECK(!seen_b);
                    seen_b = true;
                } else
                    CHECK(false);
            }
        }
        struct gb_configured_status status;
        CHECK(!gb_configured_status(module, &status));
        if (status.error) {
            struct gb_wasm_error detail = {};
            int diagnostic = gb_configured_diagnostic(module, &detail);
            fprintf(stderr,
                    "configured endpoint error %d source %u provider %d offset %u initialized %d "
                    "accepted %u go %d: diagnostic %d stage %u guest %d %s\n",
                    status.error, status.error_source, status.module.provider.fatal_error,
                    status.module.provider.fatal_offset, status.initialized, accepted, go,
                    diagnostic, (unsigned)detail.stage, detail.guest_status, detail.detail);
        }
        CHECK(!status.error);
        if (!stopping) {
            struct gb_model *m;
            int r = gb_configured_get_model(module, GB_BYTES_LITERAL("state"), &m);
            CHECK(!r || r == -ENOENT || r == -EAGAIN);
            if (!r) {
                if (cstr_column(m, "closed") == 2) {
                    CHECK(cstr_column(m, "opened") == 2 && cstr_column(m, "peer_denied") == 1 &&
                          accepted == 2 && seen_a && seen_b);
                    held = m;
                    CHECK(!gb_configured_stop(module));
                    stopping = true;
                } else
                    gb_model_release(m);
            }
        }
        if (status.closed)
            break;
        uint64_t wake = test_now() + 1'000'000;
        CHECK(!gb_configured_wait_deadline(module, wake, &wake) &&
              !gb_services_wait_deadline(cstr_services, wake, &wake));
        struct gb_io_event events[64];
        size_t count;
        CHECK(!gb_reactor_poll(cstr_reactor, events, 64, wake, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
    CHECK(stopping && accepted == (early_stop ? 1u : 2u) && !gb_configured_destroy(&module));
    if (held) {
        CHECK(cstr_column(held, "closed") == 2);
        gb_model_release(held);
    }
    gb_declarations_destroy(&declarations);
    for (unsigned i = 0; i < accepted; ++i)
        CHECK(!close(peers[i]));
    for (unsigned i = 0; i < 2; ++i)
        if (servers[i] >= 0)
            CHECK(!close(servers[i]));
    if (replacement >= 0)
        CHECK(!close(replacement));
    if (!tcp)
        CHECK(!unlinkat(root, "server", 0));
    gb_test_wipe_dir(cache);
    CHECK(!close(cache) && !unlinkat(root, "cache", AT_REMOVEDIR) && !close(root) &&
          !rmdir(directory));
    CHECK(!gb_services_progress(cstr_services));
}

static void run_configured_stream(void)
{
    char compiler[PATH_MAX], worker[PATH_MAX], preparer[PATH_MAX], resolver[PATH_MAX],
        endpoint_wasm[PATH_MAX];
    gb_test_build_path(compiler, sizeof(compiler), "libexec/gaybar-compiler");
    gb_test_build_path(worker, sizeof(worker), "gaybar-worker");
    gb_test_build_path(preparer, sizeof(preparer), "libexec/gaybar-prepare");
    gb_test_build_path(resolver, sizeof(resolver), "libexec/gaybar-resolve");
    gb_test_build_path(endpoint_wasm, sizeof(endpoint_wasm), "tests/wasm/endpoint_probe.wasm");

    unsigned before = cs_descriptors();
    gb_epoch_init(&cstr_epochs, 100);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&cstr_reactor, &config, &diagnostic) &&
          !gb_services_create(&cstr_services, cstr_reactor));
    for (unsigned tcp = 0; tcp < 2; ++tcp) {
        cstr_run_case(compiler, worker, preparer, resolver, endpoint_wasm, tcp, false, 1);
        cstr_run_case(compiler, worker, preparer, resolver, endpoint_wasm, tcp, false, 8);
        cstr_run_case(compiler, worker, preparer, resolver, endpoint_wasm, tcp, true, 1);
    }
    CHECK(!gb_services_destroy(&cstr_services) && !gb_reactor_destroy(&cstr_reactor) &&
          cs_descriptors() == before);
    printf("configured streams: real WAMR ABI%u, scoped endpoint preparation, actual NSS lookup, "
           "same-peer second connection without a new lookup, cross-endpoint denial, Unix inode "
           "replacement, one/eight credits, early stop, retained models and complete retirement "
           "passed\n",
           GB_PROVIDER_ABI);
}

/* ========================================================================== *
 * 4. provider_bus_clock_test                                                 *
 * ========================================================================== */

static struct gb_reactor *pbc_reactor;
static struct gb_services *pbc_services;
static struct gb_configured_module *pbc_instance;

static struct gb_declarations *pbc_prepare_decl(const char *text)
{
    struct gb_schema_error err = {};
    int fd = -1;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)}, 1 << 22, &err);
    if (r)
        fprintf(stderr, "schema error %d: %s\n", r, err.message);
    CHECK(r == 0);
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 22) == 0 && close(fd) == 0);
    return d;
}

static void pbc_progress_once(void)
{
    if (pbc_instance)
        CHECK(gb_configured_progress(pbc_instance) == 0);
    CHECK(gb_services_progress(pbc_services) == 0);
    for (unsigned i = 0; i < 64; ++i) {
        struct gb_service_result ev;
        int got = gb_services_next(pbc_services, &ev);
        CHECK(got >= 0);
        if (!got)
            break;
        int r = gb_configured_deliver(pbc_instance, &ev);
        CHECK(r == 0 || r == -EAGAIN);
        if (r == -EAGAIN)
            CHECK(gb_services_defer(pbc_services, ev.owner, ev.capability, ev.operation) == 0);
    }
}

static void pbc_turn(uint64_t end)
{
    pbc_progress_once();
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(pbc_services, wake, &wake) == 0);
    if (pbc_instance)
        CHECK(gb_configured_wait_deadline(pbc_instance, wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count = 0;
    CHECK(gb_reactor_poll(pbc_reactor, events, 32, wake, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

struct bus_peer_ctx {
    int listen_fd;
    uint32_t received_bytes;
};

static void *bus_peer_thread(void *arg)
{
    struct bus_peer_ctx *ctx = arg;
    int client = accept4(ctx->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(client >= 0);
    uint8_t buf[16384];
    size_t total = 0;
    while (total < 200000) {
        ssize_t n = recv(client, buf, sizeof(buf), 0);
        CHECK(n > 0);
        for (ssize_t i = 0; i < n; ++i)
            CHECK(buf[i] == 'q');
        total += (size_t)n;
    }
    ctx->received_bytes = (uint32_t)total;
    CHECK(send(client, "OK\n", 3, MSG_NOSIGNAL) == 3);
    uint8_t eof_check;
    CHECK(recv(client, &eof_check, 1, 0) == 0);
    CHECK(close(client) == 0);
    return nullptr;
}

static void pbc_test_bus_grant(const char *compiler_bin, const char *worker_bin,
                               const char *preparer_bin, int root, int cache,
                               struct gb_epoch_allocator *epochs)
{
    char sock_dir[] = "/tmp/gaybar-bus-XXXXXX";
    CHECK(mkdtemp(sock_dir) != nullptr);
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    int slen = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/my bus.sock", sock_dir);
    CHECK(slen > 0 && (size_t)slen < sizeof(sun.sun_path));

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(lfd >= 0);
    CHECK(bind(lfd, (const struct sockaddr *)&sun, sizeof(sun)) == 0);
    CHECK(listen(lfd, 4) == 0);

    char addr_env[256];
    snprintf(addr_env, sizeof(addr_env), "unix:path=%s/my%%20bus.sock,guid=0123456789abcdef",
             sock_dir);
    const char *prev_bus = getenv("DBUS_SESSION_BUS_ADDRESS");
    char *saved_bus = prev_bus ? strdup(prev_bus) : nullptr;
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", addr_env, 1) == 0);

    struct bus_peer_ctx peer = {.listen_fd = lfd};
    pthread_t th;
    CHECK(pthread_create(&th, nullptr, bus_peer_thread, &peer) == 0);

    const char *kdl = "schema 1\n"
                      "provider p module=bundle:stream_probe.wasm {\n"
                      "    (array)imports bar.monotonic_ns\n"
                      "    limits memory_pages=32 input_bytes=\"256KiB\" output_bytes=\"512KiB\" "
                      "model_bytes=\"1MiB\"\n"
                      "    grants { network kind=bus { config bus=session "
                      "service=org.freedesktop.StatusNotifierWatcher menus=#true "
                      "connect_timeout=\"2s\" connections=2 receive_bytes=\"64KiB\" "
                      "send_bytes=\"220KiB\" allocation_bytes=\"512KiB\" } }\n"
                      "}\n"
                      "view main type=text text=bus\n"
                      "output view=main\n";

    struct gb_declarations *decl = pbc_prepare_decl(kdl);
    uint64_t base_epoch = 0;
    CHECK(gb_epoch_reserve(epochs, 8, &base_epoch) == 0);
    struct gb_configured_options opts = {.compiler = compiler_bin,
                                         .worker = worker_bin,
                                         .preparer = preparer_bin,
                                         .epochs = epochs,
                                         .config_directory = root,
                                         .bundle_directory = root,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .service_budget = 2u << 20,
                                         .allocation_budget = 2u << 20,
                                         .first_epoch = base_epoch,
                                         .deadline_ns = cs_aot_deadline()};
    CHECK(gb_configured_start(&pbc_instance, pbc_reactor, pbc_services, decl, 0, &opts) == 0);

    uint64_t end = cs_aot_deadline();
    for (;;) {
        pbc_progress_once();
        struct gb_model *m = nullptr;
        int r = gb_configured_get_model(pbc_instance, GB_BYTES_LITERAL("state"), &m);
        if (!r) {
            uint32_t col_closed = 0, col_recv = 0, col_written = 0;
            struct gb_model_value vc = {}, vr = {}, vw = {};
            CHECK(gb_model_find_column(m, GB_BYTES_LITERAL("closed"), &col_closed) == 0 &&
                  gb_model_find_column(m, GB_BYTES_LITERAL("received"), &col_recv) == 0 &&
                  gb_model_find_column(m, GB_BYTES_LITERAL("written"), &col_written) == 0);
            CHECK(gb_model_get(m, 0, col_closed, &vc) == 0 &&
                  gb_model_get(m, 0, col_recv, &vr) == 0 &&
                  gb_model_get(m, 0, col_written, &vw) == 0);
            bool done = vc.integer == 1 && vr.integer == 3 && vw.integer == 1;
            gb_model_release(m);
            if (done)
                break;
        }
        struct gb_configured_status st;
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && !st.error && test_now() < end);
        pbc_turn(end);
    }

    CHECK(pthread_join(th, nullptr) == 0 && peer.received_bytes == 200000);
    end = cs_aot_deadline();
    CHECK(gb_configured_stop(pbc_instance) == 0);
    for (;;) {
        pbc_progress_once();
        struct gb_configured_status st;
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        pbc_turn(end);
    }
    CHECK(gb_configured_destroy(&pbc_instance) == 0);
    gb_declarations_destroy(&decl);

    if (saved_bus) {
        CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", saved_bus, 1) == 0);
        free(saved_bus);
    } else {
        CHECK(unsetenv("DBUS_SESSION_BUS_ADDRESS") == 0);
    }
    CHECK(close(lfd) == 0 && unlink(sun.sun_path) == 0 && rmdir(sock_dir) == 0);
}

static void *large_dbus_reply_peer(void *arg)
{
    int lfd = *(const int *)arg;
    int client = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    CHECK(client >= 0);
    enum { REPLY_BYTES = 196608 };
    int sndbuf = 512 << 10;
    (void)setsockopt(client, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    uint8_t *payload = malloc(REPLY_BYTES);
    CHECK(payload != nullptr);
    for (size_t i = 0; i < REPLY_BYTES; ++i)
        payload[i] = (uint8_t)((i * 37u + 11u) & 0xffu);
    size_t sent = 0;
    while (sent < REPLY_BYTES) {
        ssize_t n = send(client, payload + sent, REPLY_BYTES - sent, MSG_NOSIGNAL);
        CHECK(n > 0);
        sent += (size_t)n;
    }
    free(payload);
    CHECK(shutdown(client, SHUT_WR) == 0 && close(client) == 0);
    return nullptr;
}

static void pbc_test_default_bus_large_receive(const char *compiler_bin, const char *worker_bin,
                                               const char *preparer_bin, int root, int cache,
                                               struct gb_epoch_allocator *epochs)
{
    char sock_dir[] = "/tmp/gaybar-bus-lg-XXXXXX";
    CHECK(mkdtemp(sock_dir) != nullptr);
    struct sockaddr_un sun = {.sun_family = AF_UNIX};
    int slen = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/session.sock", sock_dir);
    CHECK(slen > 0 && (size_t)slen < sizeof(sun.sun_path));

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(lfd >= 0 && bind(lfd, (const struct sockaddr *)&sun, sizeof(sun)) == 0 &&
          listen(lfd, 4) == 0);

    char addr_env[256];
    snprintf(addr_env, sizeof(addr_env), "unix:path=%s/session.sock", sock_dir);
    const char *prev_bus = getenv("DBUS_SESSION_BUS_ADDRESS");
    char *saved_bus = prev_bus ? strdup(prev_bus) : nullptr;
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", addr_env, 1) == 0);

    pthread_t th;
    CHECK(pthread_create(&th, nullptr, large_dbus_reply_peer, &lfd) == 0);

    struct gb_services *bus_svc = nullptr;
    CHECK(gb_services_create(&bus_svc, pbc_reactor) == 0);
    struct gb_services *saved_svc = pbc_services;
    pbc_services = bus_svc;

    const char *kdl = "schema 1\n"
                      "provider tray module=bundle:empty_provider.wasm {\n"
                      "    limits memory_pages=16 input_bytes=\"1MiB\" output_bytes=\"256KiB\" "
                      "model_bytes=\"512KiB\"\n"
                      "    grants { bus kind=bus { config bus=session "
                      "service=org.freedesktop.StatusNotifierWatcher menus=#true } }\n"
                      "}\n"
                      "view main type=text text=tray\n"
                      "output view=main\n";

    struct gb_declarations *decl = pbc_prepare_decl(kdl);
    uint64_t base_epoch = 0;
    CHECK(gb_epoch_reserve(epochs, 8, &base_epoch) == 0);
    struct gb_configured_options opts = {.compiler = compiler_bin,
                                         .worker = worker_bin,
                                         .preparer = preparer_bin,
                                         .epochs = epochs,
                                         .config_directory = root,
                                         .bundle_directory = root,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .service_budget = 2u << 20,
                                         .allocation_budget = 2u << 20,
                                         .first_epoch = base_epoch,
                                         .deadline_ns = cs_aot_deadline()};
    CHECK(gb_configured_start(&pbc_instance, pbc_reactor, pbc_services, decl, 0, &opts) == 0);

    uint64_t end = cs_aot_deadline();
    uint64_t owner = 0;
    for (;;) {
        pbc_progress_once();
        struct gb_configured_status st = {};
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized) {
            owner = st.provider_epoch;
            break;
        }
        pbc_turn(end);
    }

    gb_capability endpoint = 0;
    struct gb_service_grant desc = {};
    for (uint64_t gen = 1; gen < 64 && !endpoint; ++gen) {
        for (uint32_t idx = 0; idx < 32; ++idx) {
            gb_capability cand = (gen << 32) | idx;
            if (gb_services_describe(pbc_services, owner, cand, &desc) == 0 &&
                desc.kind == GB_CAP_ENDPOINT && desc.source == base_epoch + 4) {
                endpoint = cand;
                break;
            }
        }
    }
    CHECK(endpoint != 0 && desc.limit == 4 && desc.result_limit == (256u << 10));

    CHECK(gb_services_stream_open(pbc_services, owner, endpoint, 1) == 0);
    gb_capability ctrl_cap = 0, read_cap = 0;
    for (;;) {
        CHECK(gb_services_progress(pbc_services) == 0);
        struct gb_service_result ev = {};
        int got = gb_services_next(pbc_services, &ev);
        CHECK(got >= 0);
        if (got) {
            CHECK(ev.capability == endpoint && ev.status == 0 && ev.bytes.length >= 24);
            memcpy(&ctrl_cap, ev.bytes.data, 8);
            memcpy(&read_cap, ev.bytes.data + 8, 8);
            CHECK(gb_services_ack(pbc_services, owner, ev.capability, ev.operation) == 0);
            break;
        }
        CHECK(test_now() < end);
        uint64_t wake = end;
        CHECK(gb_services_wait_deadline(pbc_services, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(pbc_reactor, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }

    struct gb_service_grant read_desc = {};
    CHECK(gb_services_describe(pbc_services, owner, read_cap, &read_desc) == 0 &&
          read_desc.limit == (256u << 10) && read_desc.result_limit == (256u << 10));
    CHECK(pthread_join(th, nullptr) == 0);

    size_t received = 0, max_chunk = 0;
    uint64_t op = 1;
    while (received < 196608) {
        CHECK(gb_services_stream_read(pbc_services, owner, read_cap, op) == 0);
        for (;;) {
            CHECK(gb_services_progress(pbc_services) == 0);
            struct gb_service_result ev = {};
            int got = gb_services_next(pbc_services, &ev);
            CHECK(got >= 0);
            if (got) {
                CHECK(ev.capability == read_cap && ev.operation == op && ev.status == 0 &&
                      ev.bytes.length > 0);
                for (uint32_t i = 0; i < ev.bytes.length; ++i)
                    CHECK(ev.bytes.data[i] == (uint8_t)(((received + i) * 37u + 11u) & 0xffu));
                if (ev.bytes.length > max_chunk)
                    max_chunk = ev.bytes.length;
                received += ev.bytes.length;
                CHECK(gb_services_ack(pbc_services, owner, ev.capability, ev.operation) == 0);
                break;
            }
            CHECK(test_now() < end);
            uint64_t wake = end;
            CHECK(gb_services_wait_deadline(pbc_services, wake, &wake) == 0);
            struct gb_io_event events[32];
            size_t count = 0;
            CHECK(gb_reactor_poll(pbc_reactor, events, 32, wake, &count) == 0);
            for (size_t i = 0; i < count; ++i)
                CHECK(gb_event_dispatch(&events[i]) == 0);
        }
        ++op;
    }
    CHECK(received == 196608 && max_chunk > (16u << 10));

    CHECK(gb_services_stream_close(pbc_services, owner, ctrl_cap, 1) == 0);
    for (;;) {
        CHECK(gb_services_progress(pbc_services) == 0);
        struct gb_service_result ev = {};
        int got = gb_services_next(pbc_services, &ev);
        CHECK(got >= 0);
        if (got) {
            CHECK(ev.capability == ctrl_cap && ev.status == 0);
            CHECK(gb_services_ack(pbc_services, owner, ev.capability, ev.operation) == 0);
            break;
        }
        CHECK(test_now() < end);
        uint64_t wake = end;
        CHECK(gb_services_wait_deadline(pbc_services, wake, &wake) == 0);
        struct gb_io_event events[32];
        size_t count = 0;
        CHECK(gb_reactor_poll(pbc_reactor, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }

    end = cs_aot_deadline();
    CHECK(gb_configured_stop(pbc_instance) == 0);
    for (;;) {
        pbc_progress_once();
        struct gb_configured_status st = {};
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        pbc_turn(end);
    }
    CHECK(gb_configured_destroy(&pbc_instance) == 0);
    gb_declarations_destroy(&decl);
    pbc_services = saved_svc;
    CHECK(gb_services_destroy(&bus_svc) == 0);

    if (saved_bus) {
        CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", saved_bus, 1) == 0);
        free(saved_bus);
    } else {
        CHECK(unsetenv("DBUS_SESSION_BUS_ADDRESS") == 0);
    }
    CHECK(close(lfd) == 0 && unlink(sun.sun_path) == 0 && rmdir(sock_dir) == 0);
}

static void pbc_test_formatted_clock_grant(const char *compiler_bin, const char *worker_bin,
                                           const char *preparer_bin, int root, int cache,
                                           struct gb_epoch_allocator *epochs)
{
    char etc_dir[] = "/tmp/gaybar-clk-cfg-XXXXXX";
    CHECK(mkdtemp(etc_dir) != nullptr);
    char lt_path[256], lc_path[256], tmp_lt[256];
    snprintf(lt_path, sizeof(lt_path), "%s/localtime", etc_dir);
    snprintf(tmp_lt, sizeof(tmp_lt), "%s/localtime.tmp", etc_dir);
    snprintf(lc_path, sizeof(lc_path), "%s/locale.conf", etc_dir);

    CHECK(symlink("/usr/share/zoneinfo/Europe/London", lt_path) == 0);
    FILE *lf = fopen(lc_path, "w");
    CHECK(lf && fputs("LANG=de_DE.UTF-8\n", lf) >= 0 && fclose(lf) == 0);

    CHECK(gb_services_clock_set_paths(pbc_services, epochs, 1u << 20, lt_path, lc_path) == 0);

    const char *small_kdl =
        "schema 1\n"
        "provider c module=bundle:empty_provider.wasm {\n"
        "    limits memory_pages=4 input_bytes=\"256B\" output_bytes=\"4KiB\" "
        "model_bytes=\"64KiB\"\n"
        "    grants { time kind=clock { config timezone=#true locale=#true } }\n"
        "}\n"
        "view main type=text text=clk\n"
        "output view=main\n";
    struct gb_schema_error small_err = {};
    int small_fd = -1;
    CHECK(gb_declarations_prepare_file(
              &small_fd, (struct gb_bytes){(const uint8_t *)small_kdl, (uint32_t)strlen(small_kdl)},
              1 << 22, &small_err) == -EMSGSIZE);
    CHECK(small_fd < 0);

    const char *fmt_kdl = "schema 1\n"
                          "provider c module=bundle:empty_provider.wasm {\n"
                          "    limits memory_pages=4 input_bytes=\"64KiB\" output_bytes=\"16KiB\" "
                          "model_bytes=\"64KiB\"\n"
                          "    grants { time kind=clock { config timezone=#true locale=#true } }\n"
                          "}\n"
                          "view main type=text text=clk\n"
                          "output view=main\n";
    struct gb_declarations *fmt_decl = pbc_prepare_decl(fmt_kdl);
    uint64_t small_epoch = 0;
    CHECK(gb_epoch_reserve(epochs, 8, &small_epoch) == 0);
    struct gb_configured_options small_opts = {.compiler = compiler_bin,
                                               .worker = worker_bin,
                                               .preparer = preparer_bin,
                                               .epochs = epochs,
                                               .config_directory = root,
                                               .bundle_directory = root,
                                               .cache_directory = cache,
                                               .file_parallelism = 2,
                                               .service_budget = 64,
                                               .allocation_budget = 1u << 20,
                                               .first_epoch = small_epoch,
                                               .deadline_ns = cs_aot_deadline()};
    CHECK(gb_configured_start(&pbc_instance, pbc_reactor, pbc_services, fmt_decl, 0, &small_opts) ==
              -ENOSPC &&
          pbc_instance == nullptr);

    uint64_t end = cs_aot_deadline();
    uint64_t fmt_epoch = 0;
    CHECK(gb_epoch_reserve(epochs, 8, &fmt_epoch) == 0);
    small_opts.service_budget = 1u << 20;
    small_opts.first_epoch = fmt_epoch;
    small_opts.deadline_ns = end;
    CHECK(gb_configured_start(&pbc_instance, pbc_reactor, pbc_services, fmt_decl, 0, &small_opts) ==
          0);
    for (;;) {
        pbc_progress_once();
        struct gb_configured_status st;
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized)
            break;
        pbc_turn(end);
    }
    end = cs_aot_deadline();
    CHECK(gb_configured_stop(pbc_instance) == 0);
    for (;;) {
        pbc_progress_once();
        struct gb_configured_status st;
        CHECK(gb_configured_status(pbc_instance, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        pbc_turn(end);
    }
    CHECK(gb_configured_destroy(&pbc_instance) == 0);
    gb_declarations_destroy(&fmt_decl);

    /* Verify live inotify /etc/localtime atomic swap wakes parked formatted clock wait and
     * delivers updated IANA timezone + BCP-47 locale trailer! */
    uint64_t fmt_owner = 0;
    CHECK(gb_epoch_reserve(epochs, 1, &fmt_owner) == 0);
    gb_capability fmt_cap = 0;
    struct gb_service_grant fmt_desc = {};
    CHECK(gb_services_grant_clock_formatted(pbc_services, fmt_owner, epochs, 8192,
                                            GB_CLOCK_FORMAT_TIMEZONE | GB_CLOCK_FORMAT_LOCALE,
                                            &fmt_cap) == 0 &&
          gb_services_describe(pbc_services, fmt_owner, fmt_cap, &fmt_desc) == 0);

    CHECK(gb_services_clock(pbc_services, fmt_owner, fmt_cap, 1, fmt_desc.source, 0, UINT64_MAX) ==
          0);
    uint64_t gen_before = 0;
    end = cs_aot_deadline();
    for (;;) {
        CHECK(gb_services_progress(pbc_services) == 0);
        struct gb_service_result ev = {};
        int got = gb_services_next(pbc_services, &ev);
        CHECK(got >= 0);
        if (got) {
            struct gb_clock_observation obs = {};
            struct gb_bytes tz = {}, loc = {};
            CHECK(ev.owner == fmt_owner && ev.capability == fmt_cap && ev.operation == 1 &&
                  ev.status == 0 && gb_clock_formatted_read(ev.bytes, &obs, &tz, &loc) == 0);
            CHECK(tz.length == strlen("Europe/London") &&
                  memcmp(tz.data, "Europe/London", tz.length) == 0);
            CHECK(loc.length == strlen("de-DE") && memcmp(loc.data, "de-DE", loc.length) == 0);
            gen_before = obs.generation;
            CHECK(gb_services_ack(pbc_services, fmt_owner, ev.capability, ev.operation) == 0);
            break;
        }
        CHECK(test_now() < end);
        pbc_turn(end);
    }

    CHECK(gb_services_clock(pbc_services, fmt_owner, fmt_cap, 2, fmt_desc.source, gen_before,
                            UINT64_MAX) == 0 &&
          gb_services_progress(pbc_services) == 0 && gb_reactor_flush(pbc_reactor) >= 0);
    CHECK(symlink("/usr/share/zoneinfo/America/New_York", tmp_lt) == 0 &&
          rename(tmp_lt, lt_path) == 0);
    end = cs_aot_deadline();
    for (;;) {
        CHECK(gb_services_progress(pbc_services) == 0);
        struct gb_service_result ev = {};
        int got = gb_services_next(pbc_services, &ev);
        CHECK(got >= 0);
        if (got) {
            struct gb_clock_observation obs = {};
            struct gb_bytes tz = {}, loc = {};
            CHECK(ev.owner == fmt_owner && ev.capability == fmt_cap && ev.operation == 2 &&
                  ev.status == 0 && gb_clock_formatted_read(ev.bytes, &obs, &tz, &loc) == 0);
            CHECK(obs.changes == GB_CLOCK_CHANGED && obs.generation > gen_before);
            CHECK(tz.length == strlen("America/New_York") &&
                  memcmp(tz.data, "America/New_York", tz.length) == 0);
            CHECK(loc.length == strlen("de-DE") && memcmp(loc.data, "de-DE", loc.length) == 0);
            CHECK(gb_services_ack(pbc_services, fmt_owner, ev.capability, ev.operation) == 0);
            break;
        }
        CHECK(test_now() < end);
        pbc_turn(end);
    }
    CHECK(gb_services_revoke_owner(pbc_services, fmt_owner) == 0);
    for (;;) {
        CHECK(gb_services_progress(pbc_services) == 0);
        struct gb_service_stats sst = {};
        CHECK(gb_services_stats(pbc_services, &sst) == 0 && test_now() < end);
        if (!sst.capabilities && !sst.operations && !sst.clock_pending)
            break;
        pbc_turn(end);
    }
    CHECK(unlink(lt_path) == 0 && unlink(lc_path) == 0 && rmdir(etc_dir) == 0);
}

static void run_provider_bus_clock(void)
{
    unsigned fds_before = cs_descriptors();
    char compiler_bin[PATH_MAX], worker_bin[PATH_MAX], preparer_bin[PATH_MAX], p1[PATH_MAX],
        p3[PATH_MAX];
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(p1, sizeof(p1), "tests/wasm/stream_probe.wasm");
    gb_test_build_path(p3, sizeof(p3), "tests/wasm/empty_provider.wasm");

    char root_dir[] = "/tmp/gaybar-bus-clk-XXXXXX";
    CHECK(mkdtemp(root_dir) != nullptr);
    int root = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");

    gb_test_copy_fd_into(root, "stream_probe.wasm", p1, 0600);
    gb_test_copy_fd_into(root, "empty_provider.wasm", p3, 0600);

    struct gb_ring_config rc = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&pbc_reactor, &rc, &diag) == 0 &&
          gb_services_create(&pbc_services, pbc_reactor) == 0);

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 500);

    pbc_test_bus_grant(compiler_bin, worker_bin, preparer_bin, root, cache, &epochs);
    pbc_test_default_bus_large_receive(compiler_bin, worker_bin, preparer_bin, root, cache,
                                       &epochs);
    pbc_test_formatted_clock_grant(compiler_bin, worker_bin, preparer_bin, root, cache, &epochs);

    CHECK(gb_services_destroy(&pbc_services) == 0 && gb_reactor_destroy(&pbc_reactor) == 0);

    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0);
    CHECK(unlinkat(root, "stream_probe.wasm", 0) == 0 &&
          unlinkat(root, "empty_provider.wasm", 0) == 0 &&
          unlinkat(root, "cache", AT_REMOVEDIR) == 0 && close(root) == 0 && rmdir(root_dir) == 0);
    CHECK(cs_descriptors() == fds_before);
    puts("provider bus & formatted ambient clock grants: passed");
}

/* ========================================================================== *
 * 5. scopes_test                                                             *
 * ========================================================================== */

static struct gb_scopes *sc_registries[2];
static struct gb_reactor *sc_reactor;
static struct gb_services *sc_services;
static uint64_t sc_notices;
static uint64_t sc_scan_owner;

static void sc_drain_notices(void)
{
    for (unsigned i = 0; i < 2; ++i)
        if (sc_registries[i]) {
            struct gb_scope_notice notice;
            int got;
            while ((got = gb_scopes_next(sc_registries[i], &notice)) > 0) {
                CHECK(notice.changes && (!notice.instance || !(notice.changes & GB_SCOPE_CONTEXT)));
                ++sc_notices;
            }
            CHECK(!got);
        }
}

static void sc_progress(void)
{
    for (unsigned i = 0; i < 2; ++i)
        if (sc_registries[i])
            CHECK(gb_scopes_progress(sc_registries[i], 8) == 0);
    CHECK(gb_services_progress(sc_services) == 0);
    for (unsigned j = 0; j < 64; ++j) {
        struct gb_service_result event;
        int got = gb_services_next(sc_services, &event);
        CHECK(got >= 0);
        if (!got)
            break;
        int handled = -ENOENT;
        for (unsigned i = 0; i < 2 && handled == -ENOENT; ++i)
            if (sc_registries[i])
                handled = gb_scopes_deliver(sc_registries[i], &event);
        CHECK(handled == 0 || handled == -EAGAIN);
        if (handled == -EAGAIN)
            CHECK(gb_services_defer(sc_services, event.owner, event.capability, event.operation) ==
                  0);
    }
    sc_drain_notices();
}

static void sc_turn(uint64_t end)
{
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(sc_services, wake, &wake) == 0);
    for (unsigned i = 0; i < 2; ++i)
        if (sc_registries[i])
            CHECK(gb_scopes_wait_deadline(sc_registries[i], wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(sc_reactor, events, 32, wake, &count) == 0);
    for (size_t j = 0; j < count; ++j) {
        int handled = -ENOENT;
        for (unsigned i = 0; i < 2 && handled == -ENOENT; ++i)
            if (sc_registries[i])
                handled = gb_scopes_dispatch(sc_registries[i], &events[j]);
        if (handled == -ENOENT && events[j].owner == sc_scan_owner)
            handled = gb_event_dispatch(&events[j]);
        CHECK(!handled);
    }
    sc_progress();
}

static void sc_context_ready(uint64_t id)
{
    uint64_t end = cs_aot_deadline();
    for (;;) {
        sc_progress();
        struct gb_scope_context_status status;
        CHECK(gb_scopes_context_status(sc_registries[0], id, &status) == 0 && !status.error &&
              !status.failures);
        if (status.ready)
            return;
        CHECK(test_now() < end);
        sc_turn(end);
    }
}

static struct gb_model *sc_model(const struct gb_scope_lease *lease)
{
    uint64_t end = cs_aot_deadline();
    for (;;) {
        struct gb_model *m;
        bool stale;
        int result = gb_scopes_model(lease, GB_BYTES_LITERAL("summary"), &m, &stale);
        CHECK(result == 0 || result == -ENOENT);
        if (!result) {
            CHECK(!stale);
            return m;
        }
        struct gb_configured_status status;
        CHECK(gb_scopes_instance_status(lease, &status) == 0 && !status.error && !status.closed &&
              test_now() < end);
        sc_turn(end);
    }
}

static void sc_used(struct gb_model *m)
{
    uint32_t row, column;
    struct gb_model_value v;
    CHECK(gb_model_find_row(m, 0, &row) == 0 &&
          gb_model_find_column(m, GB_BYTES_LITERAL("used"), &column) == 0 &&
          gb_model_get(m, row, column, &v) == 0 && v.present && v.integer == 1024 * 1024);
}

static struct gb_declarations *sc_compile(void)
{
    char *text = nullptr;
    size_t length;
    FILE *f = open_memstream(&text, &length);
    CHECK(f);
    fputs("schema 1\n", f);
    const char *names[] = {"global", "lazy", "output", "seat"};
    const char *scope[] = {"global", "global", "output", "seat"};
    for (unsigned i = 0; i < 4; ++i)
        fprintf(f,
                "provider \"%s\" module=bundle:memory.wasm scope=\"%s\" start=\"%s\" {\n"
                "    (array)imports bar.monotonic_ns\n"
                "    config interval=\"20ms\"\n"
                "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                "    grants {\n"
                "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                "        schedule kind=timer\n"
                "    }\n"
                "}\n",
                names[i], scope[i], i == 1 || i == 3 ? "on-demand" : "eager");
    fputs("view main type=text text=\"scope test\"\n"
          "output view=main\n",
          f);
    CHECK(fclose(f) == 0 && length <= UINT32_MAX);
    int fd;
    struct gb_schema_error error;
    CHECK(gb_declarations_prepare_file(&fd,
                                       (struct gb_bytes){(const uint8_t *)text, (uint32_t)length},
                                       1 << 24, &error) == 0);
    free(text);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 24) == 0 && close(fd) == 0);
    const uint32_t *ids;
    uint32_t count;
    CHECK(gb_declarations_provider_bucket(d, GB_SCOPE_GLOBAL, GB_START_EAGER, &ids, &count) == 0 &&
          count == 1 && ids[0] == 0);
    CHECK(gb_declarations_provider_bucket(d, GB_SCOPE_GLOBAL, GB_START_DEMAND, &ids, &count) == 0 &&
          count == 1 && ids[0] == 1);
    CHECK(gb_declarations_provider_bucket(d, GB_SCOPE_OUTPUT, GB_START_EAGER, &ids, &count) == 0 &&
          count == 1 && ids[0] == 2);
    CHECK(gb_declarations_provider_bucket(d, GB_SCOPE_SEAT, GB_START_DEMAND, &ids, &count) == 0 &&
          count == 1 && ids[0] == 3);
    return d;
}

static void sc_reload_contexts(const struct gb_scopes_options *options, int root)
{
    struct gb_bytes source =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=bundle:memory.wasm scope=output start=on-demand {\n"
                         "    (array)imports bar.monotonic_ns\n"
                         "    config interval=\"20ms\"\n"
                         "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                         "    grants {\n"
                         "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                         "        schedule kind=timer\n"
                         "    }\n"
                         "}\n"
                         "view main type=text text=scope\n"
                         "output view=main\n");
    int image;
    struct gb_schema_error error;
    struct gb_declarations *d;
    CHECK(!gb_declarations_prepare_file(&image, source, 1 << 20, &error) &&
          !gb_declarations_map_trusted(&d, image, 1 << 20) && !close(image));
    CHECK(!gb_scopes_create(&sc_registries[0], sc_reactor, sc_services, d, options));
    struct gb_scopes *r = sc_registries[0];
    uint64_t a, b;
    struct gb_scope_lease original = {}, current = {};
    CHECK(!gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &a) &&
          !gb_scopes_acquire(r, 0, (struct gb_scope_contexts){.output = a}, &original));
    struct gb_model *first = sc_model(&original);
    int file = openat(root, "replacement", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(file >= 0 && dprintf(file, "MemTotal: 4096 kB\nMemAvailable: 2048 kB\n") > 0 &&
          !close(file) && !renameat(root, "replacement", root, "meminfo"));
    CHECK(!gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &b) &&
          !gb_scopes_acquire(r, 0, (struct gb_scope_contexts){.output = b}, &current));
    gb_model_release(sc_model(&current));
    struct gb_file_scan *scan = nullptr;
    CHECK(!gb_epoch_reserve(options->epochs, 1, &sc_scan_owner) &&
          !gb_file_scan_start(&scan, sc_reactor, sc_scan_owner, d, root, root, 2, 1 << 20,
                              UINT64_C(30'000'000'000), gb_test_preparer(), false));
    uint64_t end = cs_aot_deadline();
    while (gb_file_scan_result(scan, nullptr) != 1) {
        CHECK(test_now() < end && gb_file_scan_progress(scan) >= 0 &&
              gb_file_scan_result(scan, nullptr) >= 0);
        if (gb_file_scan_result(scan, nullptr) != 1) {
            uint64_t wake = gb_file_scan_deadline(scan);
            sc_turn(wake < end ? wake : end);
        }
    }
    uint64_t abandoned = 0;
    for (unsigned commit = 0; commit < 2; ++commit) {
        end = cs_aot_deadline();
        struct gb_scope_catalog *candidate;
        CHECK(!gb_scopes_stage(r, d, scan, &candidate) && !gb_scopes_stage_unchanged(r));
        struct gb_scope_lease left = {}, right = {};
        int acquired;
        while ((acquired = gb_scopes_acquire_from(
                    r, candidate, 0, (struct gb_scope_contexts){.output = a}, &left)) == -EAGAIN) {
            CHECK(test_now() < end);
            sc_turn(end);
        }
        CHECK(!acquired && !gb_scopes_acquire_from(
                               r, candidate, 0, (struct gb_scope_contexts){.output = b}, &right));
        CHECK(left.instance != original.instance && left.instance != abandoned &&
              right.instance == current.instance);
        for (;;) {
            sc_progress();
            struct gb_configured_status candidate_status;
            CHECK(!gb_scopes_instance_status(&left, &candidate_status) && !candidate_status.error &&
                  test_now() < end);
            if (candidate_status.initialized)
                break;
            sc_turn(end);
        }
        struct gb_model *unpublished;
        bool stale_candidate;
        CHECK(gb_scopes_model(&left, GB_BYTES_LITERAL("summary"), &unpublished, &stale_candidate) ==
              -ENOENT);
        struct gb_scope_context_status status;
        CHECK(!gb_scopes_context_status(r, a, &status) && status.ready && status.instances == 1);
        if (!commit) {
            abandoned = left.instance;
            CHECK(!gb_scopes_discard(r, candidate));
            gb_model_release(sc_model(&original));
        } else {
            struct gb_scope_change changes;
            CHECK(!gb_scopes_publish(r, candidate, &changes) && changes.started == 1 &&
                  changes.retained == 1 && changes.retired == 1);
            gb_model_release(sc_model(&left));
            bool stale;
            struct gb_model *retained;
            CHECK(!gb_scopes_model(&original, GB_BYTES_LITERAL("summary"), &retained, &stale) &&
                  stale);
            gb_model_release(retained);
        }
        CHECK(!gb_scopes_release(&left) && !gb_scopes_release(&right));
    }
    gb_model_release(first);
    CHECK(!gb_file_scan_destroy(&scan) && !gb_scopes_release(&original) &&
          !gb_scopes_release(&current));
    end = cs_aot_deadline();
    CHECK(!gb_scopes_stop(r));
    for (;;) {
        sc_progress();
        struct gb_scopes_status s;
        CHECK(!gb_scopes_status(r, &s) && test_now() < end);
        if (s.closed)
            break;
        sc_turn(end);
    }
    CHECK(!gb_scopes_destroy(&sc_registries[0]));
    gb_declarations_destroy(&d);
    puts("reload scopes: two monitors pinned different inodes at the same path; rollback preserved "
         "both, commit replaced exactly one");
}

static struct gb_declarations *sc_disk_config(const char *module, const char *path,
                                              const char *name, char marker, bool keep_writer)
{
    char *source = nullptr;
    size_t size;
    FILE *f = open_memstream(&source, &size);
    CHECK(f);
    fputs("schema 1\n"
          "view main type=text text=disk\n"
          "output view=main\n",
          f);
    for (unsigned i = 0; i < 1u + keep_writer; ++i)
        fprintf(
            f,
            "provider \"%s\" module=\"%s\" start=on-demand {\n"
            "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
            "    config marker=\"%c\"\n"
            "    grants { disk kind=block { config path=\"%s\" chunk_bytes=512 writable=#true } }\n"
            "}\n",
            i ? "writer" : name, module, i ? 'A' : marker, i ? "volume" : path);
    CHECK(!fclose(f) && size < UINT32_MAX);
    struct gb_declarations *d;
    struct gb_schema_error error;
    int fd;
    CHECK(!gb_declarations_prepare_file(
              &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)size}, 1 << 20, &error) &&
          !gb_declarations_map_trusted(&d, fd, 1 << 20) && !close(fd));
    free(source);
    return d;
}

static int sc_disk_admission(const struct gb_scope_lease *lease)
{
    uint64_t end = cs_aot_deadline();
    for (;;) {
        struct gb_configured_status s;
        CHECK(!gb_scopes_instance_status(lease, &s) && test_now() < end);
        if (s.initialized || s.error)
            return s.error;
        sc_turn(end);
    }
}

static void sc_expect_marker(int fd, char marker, bool wait)
{
    uint64_t end = cs_aot_deadline();
    for (;;) {
        char byte;
        CHECK(pread(fd, &byte, 1, 0) == 1);
        if (byte == marker)
            return;
        CHECK(wait && test_now() < end);
        sc_turn(end);
    }
}

static void sc_reload_disk(const struct gb_scopes_options *options, int root, const char *program)
{
    char *module = realpath(program, nullptr);
    int fd = openat(root, "volume", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    int external = openat(root, "outside", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(module && fd >= 0 && external >= 0 && !ftruncate(fd, 4096) &&
          !ftruncate(external, 4096) && !flock(external, LOCK_EX | LOCK_NB) &&
          !linkat(root, "volume", root, "alias", 0));
    struct gb_declarations *d = sc_disk_config(module, "volume", "writer", 'A', false);
    CHECK(!gb_scopes_create(&sc_registries[0], sc_reactor, sc_services, d, options));
    struct gb_scopes *r = sc_registries[0];
    struct gb_scope_lease old = {};
    CHECK(!gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &old) && !sc_disk_admission(&old));
    sc_expect_marker(fd, 'A', true);
    const char *names[] = {"extra", "writer", "writer", "renamed"};
    const char *paths[] = {"alias", "outside", "volume", "alias"};
    for (unsigned i = 0; i < 4; ++i) {
        struct gb_declarations *next = sc_disk_config(module, paths[i], names[i], 'B', i == 0);
        struct gb_scope_catalog *stage;
        struct gb_scope_lease candidate = {};
        CHECK(!gb_scopes_stage(r, next, nullptr, &stage) &&
              !gb_scopes_acquire_from(r, stage, 0, (struct gb_scope_contexts){}, &candidate));
        CHECK(sc_disk_admission(&candidate) == (i < 2 ? -EWOULDBLOCK : 0));
        uint64_t quiet = test_now() + 25'000'000;
        do {
            sc_turn(quiet);
        } while (test_now() < quiet);
        sc_expect_marker(fd, 'A', false);
        sc_expect_marker(external, 0, false);
        CHECK(flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
        if (i == 3) {
            struct gb_scope_change change;
            CHECK(!gb_scopes_publish(r, stage, &change) && change.retired == 1 &&
                  change.started == 1);
            sc_expect_marker(fd, 'B', true);
            CHECK(flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK);
        } else
            CHECK(!gb_scopes_discard(r, stage));
        CHECK(!gb_scopes_release(&candidate));
        if (i < 3) {
            uint64_t end = cs_aot_deadline();
            for (;;) {
                struct gb_scopes_status s;
                CHECK(!gb_scopes_status(r, &s) && test_now() < end);
                if (s.instances == 1)
                    break;
                sc_turn(end);
            }
            sc_expect_marker(fd, 'A', false);
        }
        gb_declarations_destroy(&next);
    }
    CHECK(!gb_scopes_release(&old) && !gb_scopes_stop(r));
    uint64_t end = cs_aot_deadline();
    for (;;) {
        struct gb_scopes_status s;
        CHECK(!gb_scopes_status(r, &s) && test_now() < end);
        if (s.closed)
            break;
        sc_turn(end);
    }
    CHECK(!gb_scopes_destroy(&sc_registries[0]) && !flock(fd, LOCK_EX | LOCK_NB) && !close(fd) &&
          !close(external) && !unlinkat(root, "alias", 0) && !unlinkat(root, "volume", 0) &&
          !unlinkat(root, "outside", 0));
    gb_declarations_destroy(&d);
    free(module);
    puts("reload disk: resident and external locks preserved, WAMR INIT write isolated across "
         "rollback, renamed successor wrote the same inode after publication");
}

static void sc_reload_promoted_config_dir(const struct gb_scopes_options *base_opts, int root)
{
    CHECK(mkdirat(root, "runtime", 0700) == 0 && mkdirat(root, "user_cfg", 0700) == 0);
    int rt_fd = openat(root, "runtime", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int cfg_fd = openat(root, "user_cfg", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(rt_fd >= 0 && cfg_fd >= 0);

    int rt_mem = openat(rt_fd, "rt_meminfo", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(rt_mem >= 0 && dprintf(rt_mem, "MemTotal: 2048 kB\nMemAvailable: 1024 kB\n") > 0 &&
          close(rt_mem) == 0);
    int cfg_mem = openat(cfg_fd, "user_meminfo", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(cfg_mem >= 0 && dprintf(cfg_mem, "MemTotal: 4096 kB\nMemAvailable: 2048 kB\n") > 0 &&
          close(cfg_mem) == 0);
    int seed_fd = openat(root, "seed.ext4", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    uint8_t seed_block[4096];
    memset(seed_block, 0x5a, sizeof(seed_block));
    CHECK(seed_fd >= 0 && write(seed_fd, seed_block, sizeof(seed_block)) == sizeof(seed_block) &&
          close(seed_fd) == 0);

    const struct gb_bytes src1 =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=bundle:memory.wasm scope=global start=on-demand {\n"
                         "    (array)imports bar.monotonic_ns\n"
                         "    config interval=\"5ms\"\n"
                         "    limits memory_pages=64 input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
                         "    grants {\n"
                         "        stats kind=snapshot { config path=rt_meminfo max_bytes=256 }\n"
                         "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
                         "    }\n"
                         "}\n"
                         "view main type=text text=rt\n"
                         "output view=main\n");
    const struct gb_bytes src2 =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=bundle:memory.wasm scope=global start=on-demand {\n"
                         "    (array)imports bar.monotonic_ns\n"
                         "    config interval=\"5ms\"\n"
                         "    limits memory_pages=64 input_bytes=\"64KiB\" output_bytes=\"64KiB\"\n"
                         "    grants {\n"
                         "        stats kind=snapshot { config path=user_meminfo max_bytes=256 }\n"
                         "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
                         "        disk kind=block { config path=\"guest/workspace.ext4\" "
                         "chunk_bytes=4096 writable=#true seed=bundle:seed.ext4 }\n"
                         "    }\n"
                         "}\n"
                         "view main type=text text=cfg\n"
                         "output view=main\n");

    int img1 = -1, img2 = -1;
    struct gb_schema_error error = {};
    struct gb_declarations *d1 = nullptr, *d2 = nullptr;
    CHECK(gb_declarations_prepare_file(&img1, src1, 1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&d1, img1, 1 << 20) == 0 && close(img1) == 0);
    CHECK(gb_declarations_prepare_file(&img2, src2, 1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&d2, img2, 1 << 20) == 0 && close(img2) == 0);

    struct gb_scopes_options opts = *base_opts;
    opts.backend.config_directory = rt_fd;
    opts.backend.bundle_directory = root;
    CHECK(gb_scopes_create(&sc_registries[0], sc_reactor, sc_services, d1, &opts) == 0);
    struct gb_scopes *r = sc_registries[0];
    CHECK(gb_scopes_set_config_directory(nullptr, rt_fd) == -EINVAL &&
          gb_scopes_set_config_directory(r, -2) == -EBADF);

    struct gb_scope_lease initial = {};
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &initial) == 0);
    gb_model_release(sc_model(&initial));

    CHECK(gb_scopes_set_config_directory(r, cfg_fd) == 0);
    struct gb_file_scan *scan = nullptr;
    CHECK(gb_epoch_reserve(opts.epochs, 1, &sc_scan_owner) == 0 &&
          gb_file_scan_start(&scan, sc_reactor, sc_scan_owner, d2, cfg_fd, root, 2, 1 << 20,
                             UINT64_C(30'000'000'000), gb_test_preparer(), false) == 0);
    CHECK(close(rt_fd) == 0 && close(cfg_fd) == 0);

    uint64_t end = cs_aot_deadline();
    while (gb_file_scan_result(scan, nullptr) != 1) {
        CHECK(test_now() < end && gb_file_scan_progress(scan) >= 0 &&
              gb_file_scan_result(scan, nullptr) >= 0);
        if (gb_file_scan_result(scan, nullptr) != 1) {
            uint64_t wake = gb_file_scan_deadline(scan);
            sc_turn(wake < end ? wake : end);
        }
    }

    struct gb_scope_catalog *candidate = nullptr;
    CHECK(gb_scopes_stage(r, d2, scan, &candidate) == 0 && !gb_scopes_stage_unchanged(r));
    struct gb_scope_lease promoted = {};
    int acquired;
    while ((acquired = gb_scopes_acquire_from(r, candidate, 0, (struct gb_scope_contexts){},
                                              &promoted)) == -EAGAIN) {
        CHECK(test_now() < end);
        sc_turn(end);
    }
    CHECK(acquired == 0 && promoted.instance != initial.instance);
    for (;;) {
        sc_progress();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_instance_status(&promoted, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized)
            break;
        sc_turn(end);
    }
    struct gb_scope_change changes = {};
    CHECK(gb_scopes_publish(r, candidate, &changes) == 0 && changes.started == 1);
    CHECK(gb_file_scan_destroy(&scan) == 0);

    struct stat dst = {};
    CHECK(fstatat(root, "user_cfg/guest/workspace.ext4", &dst, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(dst.st_mode) && dst.st_size == 4096);
    CHECK(fstatat(root, "runtime/guest/workspace.ext4", &dst, AT_SYMLINK_NOFOLLOW) < 0 &&
          errno == ENOENT);

    CHECK(gb_scopes_release(&initial) == 0 && gb_scopes_release(&promoted) == 0 &&
          gb_scopes_stop(r) == 0 && gb_scopes_set_config_directory(r, -1) == -ESHUTDOWN);
    for (;;) {
        sc_progress();
        struct gb_scopes_status s = {};
        CHECK(gb_scopes_status(r, &s) == 0 && test_now() < end);
        if (s.closed)
            break;
        sc_turn(end);
    }
    CHECK(gb_scopes_destroy(&sc_registries[0]) == 0);
    gb_declarations_destroy(&d2);
    gb_declarations_destroy(&d1);

    CHECK(unlinkat(root, "user_cfg/guest/workspace.ext4", 0) == 0 &&
          unlinkat(root, "user_cfg/guest", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "user_cfg/user_meminfo", 0) == 0 &&
          unlinkat(root, "user_cfg", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "runtime/rt_meminfo", 0) == 0 &&
          unlinkat(root, "runtime", AT_REMOVEDIR) == 0 && unlinkat(root, "seed.ext4", 0) == 0);
}

static void run_scopes_main(void)
{
    char compiler[PATH_MAX], worker[PATH_MAX], preparer[PATH_MAX], mem_wasm[PATH_MAX],
        reload_disk_wasm[PATH_MAX];
    gb_test_build_path(compiler, sizeof(compiler), "libexec/gaybar-compiler");
    gb_test_build_path(worker, sizeof(worker), "gaybar-worker");
    gb_test_build_path(preparer, sizeof(preparer), "libexec/gaybar-prepare");
    gb_test_build_path(mem_wasm, sizeof(mem_wasm), "libexec/modules/memory.wasm");
    gb_test_build_path(reload_disk_wasm, sizeof(reload_disk_wasm), "tests/wasm/reload_disk.wasm");

    sc_notices = 0;
    sc_scan_owner = 0;
    unsigned before = cs_descriptors();
    char path[] = "/tmp/gaybar-scopes-XXXXXX";
    CHECK(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    gb_test_copy_fd_into(root, "memory.wasm", mem_wasm, 0600);
    int cache = gb_test_open_seeded_cache(root, "cache");
    int mem = openat(root, "meminfo", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(cache >= 0 && mem >= 0 &&
          dprintf(mem, "MemTotal: 2048 kB\nMemAvailable: 1024 kB\n") > 0 && close(mem) == 0);
    struct gb_declarations *d = sc_compile();
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&sc_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&sc_services, sc_reactor) == 0);
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 100);
    struct gb_scope_budget budget;
    gb_scope_budget_init(&budget, (struct gb_scope_limits){16, 1 << 20, 64 << 20});
    struct gb_scopes_options options = {.backend = {.compiler = compiler,
                                                    .worker = worker,
                                                    .preparer = preparer,
                                                    .config_directory = root,
                                                    .bundle_directory = root,
                                                    .cache_directory = cache,
                                                    .file_parallelism = 2,
                                                    .allocation_budget = 1 << 20,
                                                    .service_budget = 1 << 20},
                                        .epochs = &epochs,
                                        .budget = &budget,
                                        .metadata_bytes = 1 << 20,
                                        .starting_limit = 2,
                                        .admission_timeout_ns = UINT64_C(30'000'000'000)};
    CHECK(gb_scopes_create(&sc_registries[0], sc_reactor, sc_services, d, &options) == 0);
    uint64_t output_a, output_b, seat;
    CHECK(gb_scopes_context_open(sc_registries[0], GB_SCOPE_OUTPUT, &output_a) == 0 &&
          gb_scopes_context_open(sc_registries[0], GB_SCOPE_OUTPUT, &output_b) == 0 &&
          output_a != output_b &&
          gb_scopes_context_open(sc_registries[0], GB_SCOPE_SEAT, &seat) == 0);
    struct gb_scope_lease global_a = {}, global_b = {}, a = {}, b = {}, lazy = {}, keyboard = {},
                          invalid = {};
    CHECK(gb_scopes_acquire(sc_registries[0], 0, (struct gb_scope_contexts){output_a, seat},
                            &global_a) == 0 &&
          gb_scopes_acquire(sc_registries[0], 0, (struct gb_scope_contexts){UINT64_MAX, UINT64_MAX},
                            &global_b) == 0 &&
          global_a.instance == global_b.instance);
    CHECK(gb_scopes_acquire(sc_registries[0], 2, (struct gb_scope_contexts){seat, 0}, &invalid) ==
              -EXDEV &&
          !invalid.registry);
    CHECK(
        gb_scopes_acquire(sc_registries[0], 2, (struct gb_scope_contexts){output_a, 0}, &a) == 0 &&
        gb_scopes_acquire(sc_registries[0], 2, (struct gb_scope_contexts){output_b, 0}, &b) == 0 &&
        a.instance != b.instance);
    sc_context_ready(0);
    sc_context_ready(output_a);
    sc_context_ready(output_b);
    struct gb_scope_limits used_budget;
    CHECK(gb_scope_budget_status(&budget, &used_budget) == 0 && used_budget.instances == 3 &&
          used_budget.service_bytes == 3 * 256);
    CHECK(gb_scopes_acquire(sc_registries[0], 1, (struct gb_scope_contexts){}, &lazy) == 0 &&
          gb_scopes_acquire(sc_registries[0], 3, (struct gb_scope_contexts){output_b, seat},
                            &keyboard) == 0);
    struct gb_model *held = sc_model(&global_a);
    sc_used(held);
    struct gb_model *m = sc_model(&a);
    sc_used(m);
    gb_model_release(m);
    m = sc_model(&b);
    sc_used(m);
    gb_model_release(m);
    m = sc_model(&lazy);
    sc_used(m);
    gb_model_release(m);
    m = sc_model(&keyboard);
    sc_used(m);
    gb_model_release(m);
    uint64_t lazy_identity = lazy.instance;
    CHECK(gb_scopes_release(&lazy) == 0 && gb_scopes_release(&lazy) == -EINVAL &&
          gb_scopes_acquire(sc_registries[0], 1, (struct gb_scope_contexts){}, &lazy) == 0 &&
          lazy.instance == lazy_identity);
    CHECK(gb_scopes_context_close(sc_registries[0], output_a) == 0 &&
          gb_scopes_acquire(sc_registries[0], 2, (struct gb_scope_contexts){output_a, 0},
                            &invalid) == -ESHUTDOWN);
    uint64_t replacement;
    CHECK(gb_scopes_context_open(sc_registries[0], GB_SCOPE_OUTPUT, &replacement) == 0 &&
          replacement != output_a);
    struct gb_scope_lease newer = {};
    CHECK(gb_scopes_acquire(sc_registries[0], 2, (struct gb_scope_contexts){replacement, 0},
                            &newer) == 0 &&
          newer.instance != a.instance);
    m = sc_model(&newer);
    sc_used(m);
    gb_model_release(m);
    CHECK(gb_scopes_retire(&global_a) == 0);
    int acquired;
    uint64_t end = cs_aot_deadline();
    struct gb_scope_lease restarted = {};
    do {
        acquired = gb_scopes_acquire(sc_registries[0], 0, (struct gb_scope_contexts){}, &restarted);
        CHECK(acquired == 0 || acquired == -EAGAIN);
        if (acquired) {
            CHECK(test_now() < end);
            sc_turn(end);
        }
    } while (acquired);
    CHECK(restarted.instance != global_a.instance);
    m = sc_model(&restarted);
    sc_used(m);
    gb_model_release(m);
    bool stale;
    CHECK(gb_scopes_model(&global_a, GB_BYTES_LITERAL("summary"), &m, &stale) == 0 && stale);
    sc_used(m);
    gb_model_release(m);
    CHECK(gb_scopes_create(&sc_registries[1], sc_reactor, sc_services, d, &options) == 0);
    uint64_t foreign;
    CHECK(gb_scopes_context_open(sc_registries[1], GB_SCOPE_OUTPUT, &foreign) == 0 &&
          foreign != output_b &&
          gb_scopes_acquire(sc_registries[1], 2, (struct gb_scope_contexts){output_b, 0},
                            &invalid) == -ESTALE &&
          gb_scopes_stop(sc_registries[1]) == 0);
    end = cs_aot_deadline();
    for (;;) {
        sc_progress();
        struct gb_scopes_status status;
        CHECK(gb_scopes_status(sc_registries[1], &status) == 0);
        if (status.closed)
            break;
        CHECK(test_now() < end);
        sc_turn(end);
    }
    CHECK(gb_scopes_destroy(&sc_registries[1]) == 0);
    CHECK(gb_scopes_stop(sc_registries[0]) == 0 &&
          gb_scopes_acquire(sc_registries[0], 0, (struct gb_scope_contexts){}, &invalid) ==
              -ESHUTDOWN &&
          gb_scopes_destroy(&sc_registries[0]) == -EBUSY);
    struct gb_scope_lease *leases[] = {&global_a, &global_b, &a,     &b,
                                       &lazy,     &keyboard, &newer, &restarted};
    for (unsigned i = 0; i < sizeof(leases) / sizeof(*leases); ++i)
        CHECK(gb_scopes_release(leases[i]) == 0);
    end = cs_aot_deadline();
    for (;;) {
        sc_progress();
        struct gb_scopes_status status;
        CHECK(gb_scopes_status(sc_registries[0], &status) == 0);
        if (status.closed)
            break;
        CHECK(test_now() < end);
        sc_turn(end);
    }
    CHECK(sc_notices && gb_scopes_destroy(&sc_registries[0]) == 0 &&
          gb_scope_budget_status(&budget, &used_budget) == 0 && !used_budget.instances &&
          !used_budget.service_bytes && !used_budget.wasm_bytes);
    sc_used(held);
    gb_model_release(held);
    gb_declarations_destroy(&d);
    sc_reload_contexts(&options, root);
    sc_reload_disk(&options, root, reload_disk_wasm);
    sc_reload_promoted_config_dir(&options, root);
    CHECK(gb_services_destroy(&sc_services) == 0 && gb_reactor_destroy(&sc_reactor) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && unlinkat(root, "cache", AT_REMOVEDIR) == 0 &&
          unlinkat(root, "memory.wasm", 0) == 0 && unlinkat(root, "meminfo", 0) == 0 &&
          close(root) == 0 && rmdir(path) == 0 && cs_descriptors() == before);
    puts("provider scopes: shared globals, isolated output/seat contexts, persistent on-demand "
         "instances, hotplug identities, explicit replacement, retained models and complete "
         "retirement passed");
}

/* ========================================================================== *
 * 6. scopes_lifecycle_test                                                   *
 * ========================================================================== */

static struct gb_reactor *sl_reactor;
static struct gb_services *sl_services;
static struct gb_scopes *sl_scopes;
static uint64_t sl_scan_owner;
static uint64_t sl_admitting;

static pid_t pid_from_pidfd(int pidfd)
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

static void sl_drain_notices(void)
{
    if (!sl_scopes)
        return;
    struct gb_scope_notice notice;
    int got;
    while ((got = gb_scopes_next(sl_scopes, &notice)) > 0) {
        CHECK(notice.changes != 0);
        if (sl_admitting && notice.instance == sl_admitting)
            CHECK(!notice.error);
    }
    CHECK(got == 0);
}

static void sl_progress_all(void)
{
    if (sl_scopes)
        CHECK(gb_scopes_progress(sl_scopes, 16) == 0);
    CHECK(gb_services_progress(sl_services) == 0);
    for (unsigned j = 0; j < 64; ++j) {
        struct gb_service_result event;
        int got = gb_services_next(sl_services, &event);
        CHECK(got >= 0);
        if (!got)
            break;
        int handled = sl_scopes ? gb_scopes_deliver(sl_scopes, &event) : -ENOENT;
        CHECK(handled == 0 || handled == -EAGAIN || handled == -ENOENT);
        if (handled == -EAGAIN)
            CHECK(gb_services_defer(sl_services, event.owner, event.capability, event.operation) ==
                  0);
    }
    sl_drain_notices();
}

static void sl_turn(uint64_t end)
{
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(sl_services, wake, &wake) == 0);
    if (sl_scopes)
        CHECK(gb_scopes_wait_deadline(sl_scopes, wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count = 0;
    CHECK(gb_reactor_poll(sl_reactor, events, 32, wake, &count) == 0);
    for (size_t j = 0; j < count; ++j) {
        int handled = sl_scopes ? gb_scopes_dispatch(sl_scopes, &events[j]) : -ENOENT;
        if (handled == -ENOENT)
            handled = gb_event_dispatch(&events[j]);
        CHECK(handled == 0);
    }
    sl_progress_all();
}

static struct gb_file_scan *sl_run_scan(struct gb_epoch_allocator *epochs,
                                        struct gb_declarations *d, int root)
{
    struct gb_file_scan *scan = nullptr;
    CHECK(gb_epoch_reserve(epochs, 1, &sl_scan_owner) == 0 &&
          gb_file_scan_start(&scan, sl_reactor, sl_scan_owner, d, root, root, 2, 1 << 20,
                             UINT64_C(30'000'000'000), gb_test_preparer(), false) == 0);
    uint64_t end = cs_aot_deadline();
    while (gb_file_scan_result(scan, nullptr) != 1) {
        CHECK(test_now() < end && gb_file_scan_progress(scan) >= 0 &&
              gb_file_scan_result(scan, nullptr) >= 0);
        if (gb_file_scan_result(scan, nullptr) != 1) {
            uint64_t wake = gb_file_scan_deadline(scan);
            sl_turn(wake < end ? wake : end);
        }
    }
    return scan;
}

static pid_t find_live_worker_pid(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d != nullptr);
    pid_t found = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        char path[320], buf[512];
        snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        (void)close(fd);
        if (n <= 0)
            continue;
        buf[n] = '\0';
        const char *p = strstr(buf, "Pid:\t");
        if (!p)
            continue;
        long pid = strtol(p + 5, nullptr, 10);
        if (pid <= 1)
            continue;
        char cpath[128], comm[64] = {};
        snprintf(cpath, sizeof(cpath), "/proc/%ld/comm", pid);
        int cfd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (cfd < 0)
            continue;
        ssize_t cn = read(cfd, comm, sizeof(comm) - 1);
        (void)close(cfd);
        if (cn > 0 && strncmp(comm, "gaybar-worker", 13) == 0) {
            found = (pid_t)pid;
            break;
        }
    }
    CHECK(closedir(d) == 0 && found > 1);
    return found;
}

static void sl_close_and_destroy_scopes(void)
{
    uint64_t end = cs_aot_deadline();
    CHECK(gb_scopes_stop(sl_scopes) == 0);
    for (;;) {
        sl_progress_all();
        struct gb_scopes_status st = {};
        CHECK(gb_scopes_status(sl_scopes, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        sl_turn(end);
    }
    CHECK(gb_scopes_destroy(&sl_scopes) == 0 && !sl_scopes);
}

static void test_hot_save_restore_and_fallback(const struct gb_scopes_options *base_opts, int root)
{
    const char *kdl1 = "schema 1\n"
                       "provider p module=bundle:memory.wasm scope=global start=eager {\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"8ms\" history_samples=8\n"
                       "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                       "    grants {\n"
                       "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                       "        schedule kind=timer\n"
                       "    }\n"
                       "}\n"
                       "view main type=text text=t1\n"
                       "output view=main\n";

    struct gb_declarations *d1 = pbc_prepare_decl(kdl1);
    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d1, base_opts) == 0);

    struct gb_scope_lease lease1 = {};
    CHECK(gb_scopes_acquire(sl_scopes, 0, (struct gb_scope_contexts){}, &lease1) == 0);

    uint64_t end = cs_aot_deadline();
    for (;;) {
        sl_progress_all();
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(&lease1, GB_BYTES_LITERAL("memory_history"), &m, &stale) == 0) {
            uint32_t rows = gb_model_rows(m);
            gb_model_release(m);
            CHECK(!stale);
            if (rows >= 3)
                break;
        }
        CHECK(test_now() < end);
        sl_turn(end);
    }

    const char *kdl2 = "schema 1\n"
                       "provider p module=bundle:memory.wasm scope=global start=eager {\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"8ms\" history_samples=10\n"
                       "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                       "    grants {\n"
                       "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                       "        schedule kind=timer\n"
                       "    }\n"
                       "}\n"
                       "view main type=text text=t2\n"
                       "output view=main\n";

    struct gb_declarations *d2 = pbc_prepare_decl(kdl2);
    struct gb_file_scan *scan2 = sl_run_scan(base_opts->epochs, d2, root);
    end = cs_aot_deadline();
    struct gb_scope_catalog *cat2 = nullptr;
    CHECK(gb_scopes_stage(sl_scopes, d2, scan2, &cat2) == 0);

    struct gb_scope_lease lease2 = {};
    int acq;
    while ((acq = gb_scopes_acquire_from(sl_scopes, cat2, 0, (struct gb_scope_contexts){},
                                         &lease2)) == -EAGAIN) {
        CHECK(test_now() < end);
        sl_turn(end);
    }
    CHECK(acq == 0 && lease2.instance != lease1.instance);

    for (;;) {
        sl_progress_all();
        struct gb_configured_status st;
        CHECK(gb_scopes_instance_status(&lease2, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized)
            break;
        sl_turn(end);
    }

    struct gb_scope_change ch2 = {};
    CHECK(gb_scopes_publish(sl_scopes, cat2, &ch2) == 0 && ch2.started == 1 && ch2.retired == 1);
    CHECK(gb_file_scan_destroy(&scan2) == 0);
    CHECK(gb_scopes_release(&lease1) == 0);

    for (;;) {
        sl_progress_all();
        struct gb_configured_status st;
        CHECK(gb_scopes_instance_status(&lease2, &st) == 0 && !st.error && test_now() < end);
        struct gb_model *m = nullptr;
        bool stale = false;
        if (st.module.restore_completed &&
            gb_scopes_model(&lease2, GB_BYTES_LITERAL("memory_history"), &m, &stale) == 0) {
            uint32_t rows = gb_model_rows(m);
            uint64_t first_id = gb_model_row_id(m, 0);
            gb_model_release(m);
            CHECK(!stale && rows >= 4 && first_id == 1);
            break;
        }
        CHECK(test_now() < end);
        sl_turn(end);
    }

    const char *kdl3 = "schema 1\n"
                       "provider p module=bundle:cpu.wasm scope=global start=eager {\n"
                       "    (array)imports bar.monotonic_ns\n"
                       "    config interval=\"8ms\"\n"
                       "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                       "    grants {\n"
                       "        stats kind=snapshot { config path=proc_stat max_bytes=512 }\n"
                       "        schedule kind=timer\n"
                       "    }\n"
                       "}\n"
                       "view main type=text text=t3\n"
                       "output view=main\n";

    struct gb_declarations *d3 = pbc_prepare_decl(kdl3);
    struct gb_file_scan *scan3 = sl_run_scan(base_opts->epochs, d3, root);
    end = cs_aot_deadline();
    struct gb_scope_catalog *cat3 = nullptr;
    CHECK(gb_scopes_stage(sl_scopes, d3, scan3, &cat3) == 0);

    struct gb_scope_lease lease3 = {};
    while ((acq = gb_scopes_acquire_from(sl_scopes, cat3, 0, (struct gb_scope_contexts){},
                                         &lease3)) == -EAGAIN) {
        CHECK(test_now() < end);
        sl_turn(end);
    }
    CHECK(acq == 0 && lease3.instance != lease2.instance);
    sl_admitting = lease3.instance;

    for (;;) {
        sl_progress_all();
        struct gb_configured_status st;
        CHECK(gb_scopes_instance_status(&lease3, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized)
            break;
        sl_turn(end);
    }
    struct gb_scope_change ch3 = {};
    CHECK(gb_scopes_publish(sl_scopes, cat3, &ch3) == 0 && ch3.started == 1);
    sl_admitting = 0;
    CHECK(gb_file_scan_destroy(&scan3) == 0);
    CHECK(gb_scopes_release(&lease2) == 0);

    for (;;) {
        sl_progress_all();
        struct gb_configured_status st;
        CHECK(gb_scopes_instance_status(&lease3, &st) == 0 && test_now() < end);
        struct gb_model *m = nullptr;
        bool stale = false;
        if (st.initialized && !st.module.restore_completed && !st.error && !st.closed &&
            gb_scopes_model(&lease3, GB_BYTES_LITERAL("cpu"), &m, &stale) == 0) {
            gb_model_release(m);
            CHECK(!stale);
            break;
        }
        CHECK(test_now() < end);
        sl_turn(end);
    }

    uint64_t save, joined;
    CHECK(!gb_scopes_checkpoint(&lease3, &save) && !gb_scopes_checkpoint(&lease3, &joined) &&
          save == joined && gb_scopes_checkpoint_status(&lease3, save) == -EINPROGRESS &&
          gb_scopes_retire(&lease3) == -EAGAIN);
    while ((acq = gb_scopes_checkpoint_status(&lease3, save)) == -EINPROGRESS) {
        CHECK(test_now() < end);
        sl_turn(end);
    }
    CHECK(!acq && !gb_scopes_retire(&lease3));
    struct gb_scope_lease fresh = {};
    while ((acq = gb_scopes_acquire(sl_scopes, 0, (struct gb_scope_contexts){}, &fresh)) ==
           -EAGAIN) {
        CHECK(test_now() < end);
        sl_turn(end);
    }
    CHECK(!acq && fresh.instance != lease3.instance &&
          gb_scopes_checkpoint_status(&fresh, save) == -ESTALE);
    for (;;) {
        sl_progress_all();
        struct gb_configured_status st;
        CHECK(!gb_scopes_instance_status(&fresh, &st) && !st.error && test_now() < end);
        if (st.initialized) {
            CHECK(st.module.restore_completed);
            break;
        }
        sl_turn(end);
    }
    CHECK(!gb_scopes_release(&fresh) && !gb_scopes_release(&lease3));
    sl_close_and_destroy_scopes();
    gb_declarations_destroy(&d3);
    gb_declarations_destroy(&d2);
    gb_declarations_destroy(&d1);
}

static void test_restart_budget_and_stale_retention(const struct gb_scopes_options *base_opts)
{
    struct gb_scopes_options opts = *base_opts;
    opts.restart = (struct gb_scope_restart_policy){.max_attempts = 2,
                                                    .initial_backoff_ns = UINT64_C(40000000),
                                                    .max_backoff_ns = UINT64_C(80000000),
                                                    .window_ns = UINT64_C(30000000000),
                                                    .disabled = false,
                                                    .restart_uninitialized = true};

    const char *kdl = "schema 1\n"
                      "provider p module=bundle:memory.wasm scope=global start=eager {\n"
                      "    (array)imports bar.monotonic_ns\n"
                      "    config interval=\"10ms\"\n"
                      "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                      "    grants {\n"
                      "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                      "        schedule kind=timer\n"
                      "    }\n"
                      "}\n"
                      "view main type=text text=r\n"
                      "output view=main\n";

    struct gb_declarations *d = pbc_prepare_decl(kdl);
    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d, &opts) == 0);

    struct gb_scope_lease lease = {};
    CHECK(gb_scopes_acquire(sl_scopes, 0, (struct gb_scope_contexts){}, &lease) == 0);

    uint64_t end = cs_aot_deadline();
    uint64_t epoch0 = 0;
    for (;;) {
        sl_progress_all();
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(&lease, GB_BYTES_LITERAL("summary"), &m, &stale) == 0) {
            gb_model_release(m);
            CHECK(!stale);
            struct gb_configured_status st;
            CHECK(gb_scopes_instance_status(&lease, &st) == 0);
            epoch0 = st.provider_epoch;
            break;
        }
        CHECK(test_now() < end);
        sl_turn(end);
    }

    CHECK(kill(find_live_worker_pid(), SIGKILL) == 0);
    end = cs_aot_deadline();

    bool saw_stale_during_backoff = false;
    uint64_t epoch1 = 0;
    for (;;) {
        sl_turn(end);
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(&lease, GB_BYTES_LITERAL("summary"), &m, &stale) == 0) {
            gb_model_release(m);
            if (stale)
                saw_stale_during_backoff = true;
            struct gb_configured_status st;
            CHECK(gb_scopes_instance_status(&lease, &st) == 0);
            if (!stale && st.provider_epoch > epoch0 && st.initialized) {
                epoch1 = st.provider_epoch;
                break;
            }
        }
        CHECK(test_now() < end);
    }
    CHECK(saw_stale_during_backoff && epoch1 > epoch0);

    CHECK(kill(find_live_worker_pid(), SIGKILL) == 0);
    end = cs_aot_deadline();
    uint64_t epoch2 = 0;
    for (;;) {
        sl_turn(end);
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(&lease, GB_BYTES_LITERAL("summary"), &m, &stale) == 0) {
            gb_model_release(m);
            struct gb_configured_status st;
            CHECK(gb_scopes_instance_status(&lease, &st) == 0);
            if (!stale && st.provider_epoch > epoch1 && st.initialized) {
                epoch2 = st.provider_epoch;
                break;
            }
        }
        CHECK(test_now() < end);
    }
    CHECK(epoch2 > epoch1);

    CHECK(kill(find_live_worker_pid(), SIGKILL) == 0);
    end = cs_aot_deadline();
    for (;;) {
        sl_turn(end);
        struct gb_scope_context_status cst;
        struct gb_configured_status st_end = {};
        CHECK(gb_scopes_context_status(sl_scopes, 0, &cst) == 0 &&
              gb_scopes_instance_status(&lease, &st_end) == 0 && test_now() < end);
        if (cst.failures == 1 && st_end.closed)
            break;
    }
    struct gb_model *stale_m = nullptr;
    bool stale_flag = false;
    CHECK(gb_scopes_model(&lease, GB_BYTES_LITERAL("summary"), &stale_m, &stale_flag) == 0 &&
          stale_flag);
    gb_model_release(stale_m);

    CHECK(gb_scopes_release(&lease) == 0);
    sl_close_and_destroy_scopes();
    gb_declarations_destroy(&d);
}

static void test_shared_worker_group_scopes(const struct gb_scopes_options *base_opts)
{
    struct gb_scopes_options opts = *base_opts;
    opts.share_worker_group = true;
    opts.restart = (struct gb_scope_restart_policy){.max_attempts = 2,
                                                    .initial_backoff_ns = UINT64_C(20000000),
                                                    .max_backoff_ns = UINT64_C(40000000),
                                                    .window_ns = UINT64_C(30000000000)};

    const char *kdl = "schema 1\n"
                      "provider mem module=bundle:memory.wasm scope=global start=eager {\n"
                      "    (array)imports bar.monotonic_ns\n"
                      "    config interval=\"10ms\"\n"
                      "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                      "    grants {\n"
                      "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                      "        schedule kind=timer\n"
                      "    }\n"
                      "}\n"
                      "provider cpu module=bundle:cpu.wasm scope=global start=eager {\n"
                      "    (array)imports bar.monotonic_ns\n"
                      "    config interval=\"10ms\"\n"
                      "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                      "    grants {\n"
                      "        stats kind=snapshot { config path=proc_stat max_bytes=512 }\n"
                      "        schedule kind=timer\n"
                      "    }\n"
                      "}\n"
                      "view main type=text text=g\n"
                      "output view=main\n";

    struct gb_declarations *d = pbc_prepare_decl(kdl);
    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d, &opts) == 0);

    uint32_t idx_mem = gb_declarations_find_provider(d, GB_BYTES_LITERAL("mem"));
    uint32_t idx_cpu = gb_declarations_find_provider(d, GB_BYTES_LITERAL("cpu"));
    CHECK(idx_mem != GB_SCHEMA_NONE && idx_cpu != GB_SCHEMA_NONE);
    struct gb_scope_lease l_mem = {}, l_cpu = {};
    CHECK(gb_scopes_acquire(sl_scopes, idx_mem, (struct gb_scope_contexts){}, &l_mem) == 0);
    CHECK(gb_scopes_acquire(sl_scopes, idx_cpu, (struct gb_scope_contexts){}, &l_cpu) == 0);

    uint64_t end = cs_aot_deadline();
    for (;;) {
        sl_progress_all();
        struct gb_model *m1 = nullptr, *m2 = nullptr;
        bool s1 = false, s2 = false;
        int r1 = gb_scopes_model(&l_mem, GB_BYTES_LITERAL("summary"), &m1, &s1);
        int r2 = gb_scopes_model(&l_cpu, GB_BYTES_LITERAL("cpu"), &m2, &s2);
        if (!r1)
            gb_model_release(m1);
        if (!r2)
            gb_model_release(m2);
        if (!r1 && !r2 && !s1 && !s2)
            break;
        struct gb_configured_status st1 = {}, st2 = {};
        struct gb_scopes_status sst = {};
        (void)gb_scopes_instance_status(&l_mem, &st1);
        (void)gb_scopes_instance_status(&l_cpu, &st2);
        (void)gb_scopes_status(sl_scopes, &sst);
        if (st1.error || st2.error || test_now() >= end) {
            fprintf(stderr,
                    "group init: r1=%d r2=%d mem(init=%d err=%d busy=%d q=%u tbl=%u rev=%llu) "
                    "cpu(init=%d err=%d busy=%d q=%u tbl=%u rev=%llu) grp_workers=%u\n",
                    r1, r2, st1.initialized, st1.error, st1.module.provider.busy,
                    st1.module.provider.queued_events, st1.module.provider.tables,
                    (unsigned long long)st1.module.provider.revision, st2.initialized, st2.error,
                    st2.module.provider.busy, st2.module.provider.queued_events,
                    st2.module.provider.tables, (unsigned long long)st2.module.provider.revision,
                    sst.grouped_workers);
            CHECK(false);
        }
        sl_turn(end);
    }

    struct gb_configured_status id_st = {};
    struct gb_scope_restart_policy id_rp = {};
    CHECK(gb_scopes_status_by_id(sl_scopes, l_mem.instance, &id_st) == 0 && id_st.initialized &&
          id_st.module.memory_pages > 0 && id_st.module.memory_pages <= 64);
    CHECK(gb_scopes_restart_policy_by_id(sl_scopes, l_mem.instance, &id_rp) == 0 &&
          id_rp.max_attempts == 2);

    int gpfd = -1;
    CHECK(gb_scopes_worker_group_pidfd(sl_scopes, &gpfd) == 0 && gpfd >= 0);
    pid_t pid1 = pid_from_pidfd(gpfd);
    CHECK(pid1 > 1);

    CHECK(kill(pid1, SIGKILL) == 0);
    end = cs_aot_deadline();
    pid_t pid2 = 0;
    for (;;) {
        sl_turn(end);
        struct gb_model *m1 = nullptr, *m2 = nullptr;
        bool s1 = true, s2 = true;
        int r1 = gb_scopes_model(&l_mem, GB_BYTES_LITERAL("summary"), &m1, &s1);
        int r2 = gb_scopes_model(&l_cpu, GB_BYTES_LITERAL("cpu"), &m2, &s2);
        if (!r1)
            gb_model_release(m1);
        if (!r2)
            gb_model_release(m2);
        int npfd = -1;
        if (!r1 && !r2 && !s1 && !s2 && gb_scopes_worker_group_pidfd(sl_scopes, &npfd) == 0 &&
            npfd >= 0) {
            pid2 = pid_from_pidfd(npfd);
            if (pid2 != pid1)
                break;
        }
        CHECK(test_now() < end);
    }
    CHECK(pid2 > 1 && pid2 != pid1);

    CHECK(gb_scopes_release(&l_mem) == 0 && gb_scopes_release(&l_cpu) == 0);
    sl_close_and_destroy_scopes();
    gb_declarations_destroy(&d);
}

static void test_reload_grouping_and_dedicated_fallback(const struct gb_scopes_options *base_opts,
                                                        int root)
{
    uint64_t current_as = 0;
    CHECK(gb_address_space_current(&current_as) == 0);
    uint64_t cap_as = current_as + (UINT64_C(512) << 20);
    char kdl_grouped[2048];
    CHECK(snprintf(kdl_grouped, sizeof(kdl_grouped),
                   "schema 1\n"
                   "runtime share_worker_group=#true { restart max_attempts=4 }\n"
                   "provider mem module=bundle:memory.wasm scope=global start=eager {\n"
                   "    (array)imports bar.monotonic_ns\n"
                   "    config interval=\"10ms\"\n"
                   "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                   "    restart max_attempts=5\n"
                   "    grants {\n"
                   "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                   "        schedule kind=timer\n"
                   "    }\n"
                   "}\n"
                   "provider as_capped module=bundle:cpu.wasm scope=global start=eager {\n"
                   "    (array)imports bar.monotonic_ns\n"
                   "    config interval=\"10ms\"\n"
                   "    limits memory_pages=64 address_space_bytes=\"%" PRIu64
                   "B\" output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                   "    grants {\n"
                   "        stats kind=snapshot { config path=proc_stat max_bytes=512 }\n"
                   "        schedule kind=timer\n"
                   "    }\n"
                   "}\n"
                   "view main type=text text=rg\n"
                   "output view=main\n",
                   cap_as) < (int)sizeof(kdl_grouped));

    struct gb_declarations *d1 = pbc_prepare_decl(kdl_grouped);
    const struct gb_decl_runtime *rt1 = gb_declarations_runtime(d1);
    struct gb_scopes_options opts = *base_opts;
    opts.share_worker_group = rt1->share_worker_group;
    opts.restart = (struct gb_scope_restart_policy){
        .max_attempts = rt1->restart.max_attempts,
        .disabled = rt1->restart.disabled,
        .restart_uninitialized = rt1->restart.restart_uninitialized,
        .initial_backoff_ns = rt1->restart.initial_backoff_ns,
        .max_backoff_ns = rt1->restart.max_backoff_ns,
        .window_ns = rt1->restart.window_ns};
    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d1, &opts) == 0);

    uint32_t idx_mem = gb_declarations_find_provider(d1, GB_BYTES_LITERAL("mem"));
    uint32_t idx_as = gb_declarations_find_provider(d1, GB_BYTES_LITERAL("as_capped"));
    struct gb_scope_lease l_mem = {}, l_as = {};
    CHECK(gb_scopes_acquire(sl_scopes, idx_mem, (struct gb_scope_contexts){}, &l_mem) == 0);
    CHECK(gb_scopes_acquire(sl_scopes, idx_as, (struct gb_scope_contexts){}, &l_as) == 0);

    uint64_t end = cs_aot_deadline();
    for (;;) {
        sl_progress_all();
        struct gb_configured_status s1 = {}, s2 = {};
        if (!gb_scopes_status_by_id(sl_scopes, l_mem.instance, &s1) &&
            !gb_scopes_status_by_id(sl_scopes, l_as.instance, &s2) && s1.initialized &&
            s2.initialized)
            break;
        CHECK(!s1.error && !s2.error && test_now() < end);
        sl_turn(end);
    }
    struct gb_scopes_status sst = {};
    CHECK(gb_scopes_status(sl_scopes, &sst) == 0 && sst.grouped_workers == 1);
    struct gb_scope_restart_policy rp = {};
    CHECK(gb_scopes_restart_policy_by_id(sl_scopes, l_mem.instance, &rp) == 0 &&
          rp.max_attempts == 5);
    CHECK(gb_scopes_restart_policy_by_id(sl_scopes, l_as.instance, &rp) == 0 &&
          rp.max_attempts == 4);

    char kdl_ungrouped[2048];
    CHECK(snprintf(kdl_ungrouped, sizeof(kdl_ungrouped),
                   "schema 1\n"
                   "runtime share_worker_group=#false\n"
                   "provider mem module=bundle:memory.wasm scope=global start=eager {\n"
                   "    (array)imports bar.monotonic_ns\n"
                   "    config interval=\"10ms\"\n"
                   "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                   "    restart max_attempts=2\n"
                   "    grants {\n"
                   "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                   "        schedule kind=timer\n"
                   "    }\n"
                   "}\n"
                   "provider as_capped module=bundle:cpu.wasm scope=global start=eager {\n"
                   "    (array)imports bar.monotonic_ns\n"
                   "    config interval=\"10ms\"\n"
                   "    limits memory_pages=64 address_space_bytes=\"%" PRIu64
                   "B\" output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                   "    grants {\n"
                   "        stats kind=snapshot { config path=proc_stat max_bytes=512 }\n"
                   "        schedule kind=timer\n"
                   "    }\n"
                   "}\n"
                   "view main type=text text=rg2\n"
                   "output view=main\n",
                   cap_as) < (int)sizeof(kdl_ungrouped));

    struct gb_declarations *d2 = pbc_prepare_decl(kdl_ungrouped);
    struct gb_file_scan *scan2 = sl_run_scan(base_opts->epochs, d2, root);
    struct gb_scope_catalog *cat2 = nullptr;
    CHECK(gb_scopes_stage(sl_scopes, d2, scan2, &cat2) == 0);
    CHECK(!gb_scopes_stage_unchanged(sl_scopes));

    uint32_t idx_mem2 = gb_declarations_find_provider(d2, GB_BYTES_LITERAL("mem"));
    struct gb_scope_lease l_mem2 = {};
    int acq;
    end = cs_aot_deadline();
    while ((acq = gb_scopes_acquire_from(sl_scopes, cat2, idx_mem2, (struct gb_scope_contexts){},
                                         &l_mem2)) == -EAGAIN) {
        CHECK(test_now() < end);
        sl_turn(end);
    }
    CHECK(acq == 0 && l_mem2.instance != l_mem.instance);
    for (;;) {
        sl_progress_all();
        struct gb_configured_status s_new = {};
        CHECK(gb_scopes_status_by_id(sl_scopes, l_mem2.instance, &s_new) == 0 && !s_new.error &&
              test_now() < end);
        if (s_new.initialized)
            break;
        sl_turn(end);
    }
    struct gb_scope_change ch = {};
    CHECK(gb_scopes_publish(sl_scopes, cat2, &ch) == 0 && ch.started >= 1);
    CHECK(gb_file_scan_destroy(&scan2) == 0);
    CHECK(gb_scopes_release(&l_mem) == 0);

    CHECK(gb_scopes_restart_policy_by_id(sl_scopes, l_mem2.instance, &rp) == 0 &&
          rp.max_attempts == 2);
    CHECK(gb_scopes_restart_policy_by_id(sl_scopes, l_as.instance, &rp) == 0 &&
          rp.max_attempts == 3);

    CHECK(gb_scopes_release(&l_mem2) == 0 && gb_scopes_release(&l_as) == 0);
    sl_close_and_destroy_scopes();
    gb_declarations_destroy(&d2);
    gb_declarations_destroy(&d1);
}

static void test_auto_stream_and_image_theme_grants(const struct gb_scopes_options *base_opts,
                                                    const char *root_dir, const char *resolver_bin)
{
    char mpd_dir[4096];
    CHECK(snprintf(mpd_dir, sizeof(mpd_dir), "%s/mpd", root_dir) < (int)sizeof(mpd_dir));
    CHECK(mkdir(mpd_dir, 0700) == 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    CHECK(snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/socket", mpd_dir) <
          (int)sizeof(addr.sun_path));
    int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(sock >= 0 && bind(sock, (const struct sockaddr *)&addr, sizeof(addr)) == 0 &&
          listen(sock, 1) == 0);

    const char *old_xdg = getenv("XDG_RUNTIME_DIR");
    char saved_xdg[512] = {};
    bool had_xdg = old_xdg != nullptr;
    if (had_xdg)
        snprintf(saved_xdg, sizeof(saved_xdg), "%s", old_xdg);
    CHECK(setenv("XDG_RUNTIME_DIR", root_dir, 1) == 0);
    (void)unsetenv("MPD_HOST");
    (void)unsetenv("MPD_PORT");

    const char *kdl = "schema 1\n"
                      "provider mem module=bundle:memory.wasm scope=global start=eager {\n"
                      "    (array)imports bar.monotonic_ns\n"
                      "    config interval=\"10ms\"\n"
                      "    limits memory_pages=64 input_bytes=\"64KiB\" output_bytes=\"64KiB\" "
                      "model_bytes=\"1MiB\"\n"
                      "    grants {\n"
                      "        stats kind=snapshot { config path=meminfo max_bytes=256 }\n"
                      "        schedule kind=timer\n"
                      "        mpd_sock kind=stream\n"
                      "        icons kind=image-decode { config allocation_bytes=\"512KiB\" "
                      "worker_bytes=\"512KiB\" theme=Adwaita { (array)theme_dirs \"/tmp\" } }\n"
                      "    }\n"
                      "}\n"
                      "view main type=text text=auto\n"
                      "output view=main\n";

    struct gb_declarations *d = pbc_prepare_decl(kdl);
    struct gb_scopes_options opts = *base_opts;
    opts.backend.resolver = resolver_bin;
    opts.backend.pixels = base_opts->backend.worker;
    opts.backend.service_budget = 8u << 20;
    opts.backend.allocation_budget = 8u << 20;

    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d, &opts) == 0);
    struct gb_scope_lease lease = {};
    CHECK(gb_scopes_acquire(sl_scopes, 0, (struct gb_scope_contexts){}, &lease) == 0);
    uint64_t end = cs_aot_deadline();
    for (;;) {
        sl_progress_all();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_status_by_id(sl_scopes, lease.instance, &st) == 0 && !st.error &&
              test_now() < end);
        if (st.initialized)
            break;
        sl_turn(end);
    }
    CHECK(gb_scopes_release(&lease) == 0);
    sl_close_and_destroy_scopes();

    CHECK(setenv("MPD_HOST", "localhost", 1) == 0 && setenv("MPD_PORT", "6602", 1) == 0);
    CHECK(gb_scopes_create(&sl_scopes, sl_reactor, sl_services, d, &opts) == 0);
    lease = (struct gb_scope_lease){};
    CHECK(gb_scopes_acquire(sl_scopes, 0, (struct gb_scope_contexts){}, &lease) == 0);
    end = cs_aot_deadline();
    for (;;) {
        sl_progress_all();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_status_by_id(sl_scopes, lease.instance, &st) == 0 && !st.error &&
              test_now() < end);
        if (st.initialized)
            break;
        sl_turn(end);
    }
    CHECK(gb_scopes_release(&lease) == 0);
    sl_close_and_destroy_scopes();

    gb_declarations_destroy(&d);
    CHECK(close(sock) == 0 && unlink(addr.sun_path) == 0 && rmdir(mpd_dir) == 0);
    (void)unsetenv("MPD_HOST");
    (void)unsetenv("MPD_PORT");
    if (had_xdg)
        CHECK(setenv("XDG_RUNTIME_DIR", saved_xdg, 1) == 0);
    else
        (void)unsetenv("XDG_RUNTIME_DIR");
}

static void run_scopes_lifecycle(void)
{
    unsigned fds_before = cs_descriptors();
    char compiler_bin[PATH_MAX], worker_bin[PATH_MAX], preparer_bin[PATH_MAX],
        resolver_bin[PATH_MAX], mem_wasm[PATH_MAX], cpu_wasm[PATH_MAX];
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(resolver_bin, sizeof(resolver_bin), "libexec/gaybar-resolve");
    gb_test_build_path(mem_wasm, sizeof(mem_wasm), "libexec/modules/memory.wasm");
    gb_test_build_path(cpu_wasm, sizeof(cpu_wasm), "libexec/modules/cpu.wasm");

    char root_dir[] = "/tmp/gaybar-scopes-life-XXXXXX";
    CHECK(mkdtemp(root_dir) != nullptr);
    int root = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");

    gb_test_copy_fd_into(root, "memory.wasm", mem_wasm, 0600);
    gb_test_copy_fd_into(root, "cpu.wasm", cpu_wasm, 0600);

    int mf = openat(root, "meminfo", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(mf >= 0 && dprintf(mf, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n") > 0 &&
          close(mf) == 0);
    int pf = openat(root, "proc_stat", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(pf >= 0 &&
          dprintf(pf, "cpu  100 0 50 850 0 0 0 0 0 0\ncpu0 100 0 50 850 0 0 0 0 0 0\n") > 0 &&
          close(pf) == 0);

    struct gb_ring_config rc = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&sl_reactor, &rc, &diag) == 0 &&
          gb_services_create(&sl_services, sl_reactor) == 0);

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 100);
    struct gb_scope_budget budget;
    gb_scope_budget_init(&budget, (struct gb_scope_limits){16, 16ULL << 20, 64ULL << 20});
    struct gb_scopes_options opts = {.backend = {.compiler = compiler_bin,
                                                 .worker = worker_bin,
                                                 .preparer = preparer_bin,
                                                 .epochs = &epochs,
                                                 .config_directory = root,
                                                 .bundle_directory = root,
                                                 .cache_directory = cache,
                                                 .file_parallelism = 2,
                                                 .service_budget = 2u << 20,
                                                 .allocation_budget = 2u << 20},
                                     .epochs = &epochs,
                                     .budget = &budget,
                                     .metadata_bytes = 2u << 20,
                                     .starting_limit = 4,
                                     .admission_timeout_ns = UINT64_C(30'000'000'000)};

    test_hot_save_restore_and_fallback(&opts, root);
    test_restart_budget_and_stale_retention(&opts);
    test_shared_worker_group_scopes(&opts);
    test_reload_grouping_and_dedicated_fallback(&opts, root);
    test_auto_stream_and_image_theme_grants(&opts, root_dir, resolver_bin);

    CHECK(gb_services_destroy(&sl_services) == 0 && gb_reactor_destroy(&sl_reactor) == 0);

    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0);
    CHECK(unlinkat(root, "memory.wasm", 0) == 0 && unlinkat(root, "cpu.wasm", 0) == 0 &&
          unlinkat(root, "meminfo", 0) == 0 && unlinkat(root, "proc_stat", 0) == 0 &&
          unlinkat(root, "cache", AT_REMOVEDIR) == 0 && close(root) == 0 && rmdir(root_dir) == 0);
    CHECK(cs_descriptors() == fds_before);
    puts("scopes lifecycle: hot save/restore, incompatible-state fallback, restart budgets and "
         "shared worker groups passed");
}

/* ========================================================================== *
 * 7. scopes_action_test                                                      *
 * ========================================================================== */

static struct gb_scopes *sa_registry;
static struct gb_reactor *sa_reactor;
static struct gb_services *sa_services;
static uint64_t sa_instances[4];
static bool sa_completed_notice[4];

static void sa_progress(uint64_t end)
{
    CHECK(test_now() < end && !gb_scopes_progress(sa_registry, 16) &&
          !gb_services_progress(sa_services));
    struct gb_service_result event;
    int got;
    while ((got = gb_services_next(sa_services, &event)) > 0) {
        int r = gb_scopes_deliver(sa_registry, &event);
        CHECK(!r || r == -EAGAIN);
        if (r) {
            CHECK(!gb_services_defer(sa_services, event.owner, event.capability, event.operation));
            break;
        }
    }
    CHECK(got >= 0);
    struct gb_scope_notice notice;
    while ((got = gb_scopes_next(sa_registry, &notice)) > 0)
        if (notice.changes & GB_SCOPE_ACTION)
            for (unsigned i = 0; i < 4; ++i)
                if (sa_instances[i] == notice.instance)
                    sa_completed_notice[i] = true;
    CHECK(!got);
    uint64_t wake = end;
    CHECK(!gb_scopes_wait_deadline(sa_registry, wake, &wake) &&
          !gb_services_wait_deadline(sa_services, wake, &wake));
    struct gb_io_event events[32];
    size_t count;
    uint64_t poll = test_now() + 1'000'000;
    if (poll < wake)
        wake = poll;
    CHECK(!gb_reactor_poll(sa_reactor, events, 32, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_scopes_dispatch(sa_registry, &events[i]));
}

static uint64_t sa_ready(const struct gb_scope_lease *lease, uint64_t end)
{
    for (;;) {
        struct gb_configured_status status;
        CHECK(!gb_scopes_instance_status(lease, &status) && !status.error);
        if (status.initialized && !status.module.provider.busy)
            return status.provider_epoch;
        sa_progress(end);
    }
}

static struct gb_action sa_prepare(uint8_t image[256], const char *name)
{
    uint32_t n = (uint32_t)strlen(name), length;
    gb_put_u32(image, n);
    memcpy(image + 4, name, n);
    CHECK(!gb_config_encode_u64(image + 4 + n, 252 - n, GB_BYTES_LITERAL("token"), UINT64_MAX,
                                &length));
    struct gb_action action;
    CHECK(!gb_action_open(&action, (struct gb_bytes){image, 4 + n + length}));
    return action;
}

static void sa_finished(struct gb_scope_action *action, enum gb_action_outcome expected,
                        uint64_t end)
{
    struct gb_action_result result;
    int r;
    while ((r = gb_scopes_action_status(action, &result)) == -EINPROGRESS)
        sa_progress(end);
    CHECK(!r && result.outcome == expected);
    struct gb_action_handle handle;
    CHECK(gb_scopes_action_next(sa_registry, action->lifetime.instance, &handle, &result) == 1 &&
          handle.epoch == action->handle.epoch && handle.operation == action->handle.operation);
}

static void run_scopes_action(void)
{
    char compiler[PATH_MAX], worker[PATH_MAX], preparer[PATH_MAX], action_wasm[PATH_MAX];
    gb_test_build_path(compiler, sizeof(compiler), "libexec/gaybar-compiler");
    gb_test_build_path(worker, sizeof(worker), "gaybar-worker");
    gb_test_build_path(preparer, sizeof(preparer), "libexec/gaybar-prepare");
    gb_test_build_path(action_wasm, sizeof(action_wasm), "tests/wasm/action_probe.wasm");

    memset(sa_completed_notice, 0, sizeof(sa_completed_notice));
    unsigned before = cs_descriptors();
    char directory[] = "/tmp/gaybar-scope-actions-XXXXXX";
    CHECK(mkdtemp(directory));
    int cache = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0 && fchmod(cache, 0700) == 0);
    gb_test_seed_cache(cache);
    char *module = realpath(action_wasm, nullptr);
    CHECK(module);
    char source[4096];
    int length = snprintf(source, sizeof(source),
                          "schema 1\n"
                          "provider global module=\"%s\" start=on-demand { limits memory_pages=256 "
                          "pending_events=4 }\n"
                          "provider output module=\"%s\" scope=output start=on-demand { limits "
                          "memory_pages=256 pending_events=4 }\n"
                          "provider seat module=\"%s\" scope=seat start=on-demand { limits "
                          "memory_pages=256 pending_events=4 }\n"
                          "view main type=text text=actions\n"
                          "output view=main\n",
                          module, module, module);
    free(module);
    CHECK(length > 0 && (size_t)length < sizeof(source));
    struct gb_schema_error error;
    int fd;
    CHECK(!gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)source, (uint32_t)length},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, fd, 1 << 24) && !close(fd));
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&sa_reactor, &ring, &diagnostic) &&
          !gb_services_create(&sa_services, sa_reactor));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 100);
    struct gb_scope_budget budget;
    gb_scope_budget_init(&budget, (struct gb_scope_limits){8, 1 << 20, 128 << 20});
    struct gb_scopes_options options = {.backend = {.compiler = compiler,
                                                    .worker = worker,
                                                    .preparer = preparer,
                                                    .config_directory = cache,
                                                    .bundle_directory = cache,
                                                    .cache_directory = cache,
                                                    .file_parallelism = 2,
                                                    .allocation_budget = 1 << 20,
                                                    .service_budget = 1 << 20},
                                        .epochs = &epochs,
                                        .budget = &budget,
                                        .metadata_bytes = 1 << 20,
                                        .starting_limit = 2,
                                        .admission_timeout_ns = 20'000'000'000};
    CHECK(!gb_scopes_create(&sa_registry, sa_reactor, sa_services, declarations, &options));
    uint64_t outputs[2], seat;
    CHECK(!gb_scopes_context_open(sa_registry, GB_SCOPE_OUTPUT, &outputs[0]) &&
          !gb_scopes_context_open(sa_registry, GB_SCOPE_OUTPUT, &outputs[1]) &&
          !gb_scopes_context_open(sa_registry, GB_SCOPE_SEAT, &seat));
    struct gb_scope_lease leases[4] = {};
    CHECK(
        !gb_scopes_acquire(sa_registry, 0, (struct gb_scope_contexts){}, &leases[0]) &&
        !gb_scopes_acquire(sa_registry, 1, (struct gb_scope_contexts){outputs[0], 0}, &leases[1]) &&
        !gb_scopes_acquire(sa_registry, 1, (struct gb_scope_contexts){outputs[1], 0}, &leases[2]) &&
        !gb_scopes_acquire(sa_registry, 2, (struct gb_scope_contexts){0, seat}, &leases[3]));
    uint64_t end = test_now() + 45'000'000'000, owner[4];
    for (unsigned i = 0; i < 4; ++i) {
        sa_instances[i] = leases[i].instance;
        owner[i] = sa_ready(&leases[i], end);
    }
    uint8_t echo_image[256], hold_image[256];
    struct gb_action echo = sa_prepare(echo_image, "echo"), hold = sa_prepare(hold_image, "hold");
    struct gb_scope_action actions[4] = {}, rejected = {};
    CHECK(gb_scopes_action_submit_borrowed(&leases[1], owner[2], &echo, &rejected) == -ESTALE &&
          !rejected.lifetime.registry);
    CHECK(gb_scopes_action_submit_epoch(sa_registry, 1, owner[0], &echo, &rejected) == -ESTALE &&
          gb_scopes_action_submit_epoch(sa_registry, 0, 0, &echo, &rejected) == -ESTALE &&
          gb_scopes_action_submit_epoch(sa_registry, 0, UINT64_MAX, &echo, &rejected) == -ESTALE &&
          !rejected.lifetime.registry);
    CHECK(!gb_scopes_action_submit_epoch(sa_registry, 0, owner[0], &echo, &actions[0]) &&
          !gb_scopes_action_submit_borrowed(&leases[1], owner[1], &hold, &actions[1]) &&
          !gb_scopes_action_submit_borrowed(&leases[2], owner[2], &echo, &actions[2]));
    uint64_t wake;
    CHECK(!gb_scopes_wait_deadline(sa_registry, UINT64_MAX, &wake) && !wake);
    CHECK(gb_scopes_action_release(&actions[1]) == -EBUSY);
    sa_finished(&actions[0], GB_ACTION_SUCCEEDED, end);
    sa_finished(&actions[2], GB_ACTION_SUCCEEDED, end);
    (void)sa_ready(&leases[1], end);
    CHECK(!gb_scopes_action_submit_borrowed(&leases[3], owner[3], &hold, &actions[3]));
    CHECK(!gb_scopes_context_close(sa_registry, seat));
    CHECK(!gb_scopes_release(&leases[1]) && !gb_scopes_context_close(sa_registry, outputs[0]));
    sa_finished(&actions[1], GB_ACTION_UNKNOWN, end);
    sa_finished(&actions[3], GB_ACTION_NOT_SENT, end);
    CHECK(gb_scopes_action_submit_borrowed(&leases[3], owner[3], &echo, &rejected) == -ESHUTDOWN);
    CHECK(gb_scopes_action_submit_epoch(sa_registry, 2, owner[3], &echo, &rejected) == -ESHUTDOWN &&
          !rejected.lifetime.registry);
    struct gb_scope_action wrong = actions[2];
    wrong.lifetime = actions[1].lifetime;
    struct gb_action_result result;
    CHECK(gb_scopes_action_status(&wrong, &result) == -ESTALE &&
          gb_scopes_action_release(&wrong) == -ESTALE);
    CHECK(!gb_scopes_retire(&leases[0]) && !gb_scopes_release(&leases[0]));
    struct gb_scope_lease replacement = {};
    int r;
    while ((r = gb_scopes_acquire(sa_registry, 0, (struct gb_scope_contexts){}, &replacement)) ==
           -EAGAIN)
        sa_progress(end);
    CHECK(!r && replacement.instance != sa_instances[0]);
    uint64_t new_owner = sa_ready(&replacement, end);
    CHECK(new_owner != owner[0] &&
          gb_scopes_action_submit_borrowed(&replacement, owner[0], &echo, &rejected) == -ESTALE);
    CHECK(gb_scopes_action_submit_epoch(sa_registry, 0, owner[0], &echo, &rejected) == -ESHUTDOWN &&
          !rejected.lifetime.registry);
    sa_finished(&actions[0], GB_ACTION_SUCCEEDED, end);
    for (unsigned i = 0; i < 4; ++i) {
        while (!sa_completed_notice[i])
            sa_progress(end);
        CHECK(!gb_scopes_action_release(&actions[i]) && !actions[i].lifetime.registry);
    }
    CHECK(!gb_scopes_release(&leases[2]) && !gb_scopes_release(&leases[3]) &&
          !gb_scopes_release(&replacement) && !gb_scopes_stop(sa_registry));
    for (;;) {
        struct gb_scopes_status status;
        CHECK(!gb_scopes_status(sa_registry, &status) && !status.retirement_error);
        if (status.closed && !status.instances && !status.notices)
            break;
        sa_progress(end);
    }
    CHECK(!gb_scopes_destroy(&sa_registry) && !gb_services_destroy(&sa_services) &&
          !gb_reactor_destroy(&sa_reactor));
    gb_declarations_destroy(&declarations);
    gb_test_wipe_dir(cache);
    CHECK(!close(cache) && !rmdir(directory) && cs_descriptors() == before);
    puts("scoped actions: actual WAMR, exact global/output/seat instances, prompt scheduling, "
         "completion-only notices, view/context retirement, queued versus offered outcomes, "
         "replacement, stale authority and full lease reclamation passed");
}

/* ========================================================================== *
 * 8. scopes_fault_test                                                       *
 * ========================================================================== */

static struct gb_epoch_allocator sf_epochs;
static struct gb_scope_budget sf_budget;
static struct gb_scopes_options sf_options;
static struct gb_declarations *sf_declarations;

static struct gb_scopes *sf_create(void)
{
    struct gb_scopes *r;
    CHECK(gb_scopes_create(&r, (void *)&sf_options, (void *)&sf_options, sf_declarations,
                           &sf_options) == 0);
    return r;
}

static void sf_notices(struct gb_scopes *r)
{
    struct gb_scope_notice n;
    while (gb_scopes_next(r, &n) == 1) {
    }
}

static void sf_shutdown(struct gb_scopes **r)
{
    CHECK(gb_scopes_stop(*r) == 0);
    for (unsigned i = 0; i < 100000; ++i) {
        CHECK(gb_scopes_progress(*r, 17) == 0);
        sf_notices(*r);
        struct gb_scopes_status status;
        CHECK(gb_scopes_status(*r, &status) == 0);
        if (status.closed) {
            CHECK(gb_scopes_destroy(r) == 0);
            return;
        }
        uint64_t wake;
        CHECK(gb_scopes_wait_deadline(*r, UINT64_MAX, &wake) == 0);
        if (wake && wake != UINT64_MAX)
            sf_fake_time = wake;
    }
    CHECK(false);
}

static void sf_setup(void)
{
    const struct gb_bytes source =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider a module=a start=on-demand { limits memory_pages=1 }\n"
                         "provider b module=b start=on-demand { limits memory_pages=1 }\n"
                         "view main type=text text=\"\"\n"
                         "output view=main\n");
    int fd;
    struct gb_schema_error error;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&sf_declarations, fd, 1 << 20) == 0 && close(fd) == 0);
    gb_epoch_init(&sf_epochs, 1);
    gb_scope_budget_init(&sf_budget, (struct gb_scope_limits){100, UINT64_MAX, UINT64_MAX});
    sf_options = (struct gb_scopes_options){.epochs = &sf_epochs,
                                            .budget = &sf_budget,
                                            .metadata_bytes = 8 << 20,
                                            .starting_limit = 2,
                                            .admission_timeout_ns = 100,
                                            .backend = {.compiler = "unused",
                                                        .worker = "unused",
                                                        .preparer = "unused",
                                                        .config_directory = -1,
                                                        .bundle_directory = -1,
                                                        .cache_directory = -1}};
}

static void run_scopes_fault(void)
{
    sf_behavior = SF_NORMAL;
    sf_fake_time = 1000;
    sf_started = sf_destroyed = sf_destroy_failures = sf_duplicate_calls = sf_fail_duplicate = 0;
    sf_fail_allocation = false;
    g_cs_wrap_mode = CS_WRAP_SCOPES_FAULT;

    sf_setup();
    struct gb_scopes *r;
    sf_fail_allocation = true;
    CHECK(gb_scopes_create(&r, (void *)&sf_options, (void *)&sf_options, sf_declarations,
                           &sf_options) == -ENOMEM &&
          !r);
    sf_fail_allocation = false;
    int directory = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0);
    sf_options.backend.config_directory = sf_options.backend.bundle_directory =
        sf_options.backend.cache_directory = directory;
    for (unsigned i = 1; i <= 3; ++i) {
        sf_duplicate_calls = 0;
        sf_fail_duplicate = i;
        CHECK(gb_scopes_create(&r, (void *)&sf_options, (void *)&sf_options, sf_declarations,
                               &sf_options) == -EMFILE &&
              !r);
    }
    sf_fail_duplicate = 0;
    sf_options.backend.config_directory = sf_options.backend.bundle_directory =
        sf_options.backend.cache_directory = -1;
    CHECK(close(directory) == 0);
    r = sf_create();
    uint64_t context = 99, before = atomic_load_explicit(&sf_epochs.next, memory_order_relaxed);
    struct gb_scope_lease a = {}, b = {};
    sf_fail_allocation = true;
    CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &context) == -ENOMEM && context == 99 &&
          gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == -ENOMEM && !a.registry &&
          atomic_load_explicit(&sf_epochs.next, memory_order_relaxed) == before);
    sf_fail_allocation = false;
    sf_behavior = SF_BUSY;
    sf_started = sf_destroyed = 0;
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0 &&
          gb_scopes_acquire(r, 1, (struct gb_scope_contexts){}, &b) == 0);
    for (unsigned i = 0; i < 4 && sf_started < 2; ++i)
        CHECK(gb_scopes_progress(r, 1) == 0);
    CHECK(sf_started == 2);
    CHECK(gb_scopes_release(&a) == 0 && gb_scopes_release(&b) == 0);
    sf_shutdown(&r);
    CHECK(sf_destroyed == 2 && !sf_budget.used.instances);

    sf_options.starting_limit = 1;
    sf_behavior = SF_STALLED;
    sf_started = sf_destroyed = 0;
    r = sf_create();
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0 &&
          gb_scopes_acquire(r, 1, (struct gb_scope_contexts){}, &b) == 0 &&
          gb_scopes_progress(r, 1) == 0 && sf_started == 1);
    uint64_t wake;
    CHECK(gb_scopes_wait_deadline(r, UINT64_MAX, &wake) == 0 && wake == sf_fake_time + 100);
    sf_fake_time = wake;
    CHECK(gb_scopes_progress(r, 1) == 0 && sf_started == 1);
    struct gb_configured_status state;
    CHECK(gb_scopes_instance_status(&b, &state) == 0 && state.closed && state.error == -ETIMEDOUT);
    CHECK(gb_scopes_release(&a) == 0 && gb_scopes_release(&b) == 0);
    sf_shutdown(&r);
    CHECK(!sf_budget.used.instances);

    sf_behavior = SF_FAIL_START;
    sf_started = 0;
    sf_options.starting_limit = 2;
    r = sf_create();
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0 &&
          gb_scopes_progress(r, 1) == 0 &&
          gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &b) == 0 &&
          a.instance == b.instance && sf_started == 1);
    CHECK(gb_scopes_instance_status(&a, &state) == 0 && state.closed && state.error == -ENOEXEC &&
          !sf_budget.used.instances);
    CHECK(gb_scopes_release(&a) == 0 && gb_scopes_release(&b) == 0);
    sf_shutdown(&r);

    sf_behavior = SF_NORMAL;
    sf_started = sf_destroyed = 0;
    r = sf_create();
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0 &&
          gb_scopes_progress(r, 1) == 0 && gb_scopes_retire(&a) == 0 && gb_scopes_release(&a) == 0);
    sf_notices(r);
    sf_destroy_failures = 1;
    for (unsigned i = 0; i < 8 && !r->earliest; ++i) {
        CHECK(gb_scopes_progress(r, 1) == 0);
        sf_notices(r);
    }
    CHECK(r->earliest && r->retirement_error == -EAGAIN && !sf_destroyed &&
          gb_scopes_wait_deadline(r, UINT64_MAX, &wake) == 0 && wake == sf_fake_time + 1'000'000);
    for (unsigned i = 0; i < 20; ++i)
        CHECK(gb_scopes_progress(r, 1) == 0 && !sf_destroyed);
    sf_fake_time = wake;
    CHECK(gb_scopes_progress(r, 1) == 0 && sf_destroyed == 1);
    sf_shutdown(&r);

    r = sf_create();
    r->options.metadata_bytes = r->allocation + sizeof(struct scope_context);
    CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &context) == 0);
    uint64_t rejected = 99;
    CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &rejected) == -ENOSPC && rejected == 99);
    sf_shutdown(&r);

    sf_budget.limit.instances = 1;
    r = sf_create();
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0);
    before = atomic_load_explicit(&sf_epochs.next, memory_order_relaxed);
    CHECK(gb_scopes_acquire(r, 1, (struct gb_scope_contexts){}, &b) == -ENOSPC && !b.registry &&
          atomic_load_explicit(&sf_epochs.next, memory_order_relaxed) == before);
    CHECK(gb_scopes_release(&a) == 0);
    sf_shutdown(&r);
    sf_budget.limit.instances = 100;

    r = sf_create();
    for (unsigned i = 0; i < 10000; ++i)
        CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &context) == 0);
    sf_shutdown(&r);
    CHECK(!sf_budget.used.instances && !sf_budget.used.service_bytes && !sf_budget.used.wasm_bytes);
    gb_declarations_destroy(&sf_declarations);

    const struct gb_bytes eager = GB_BYTES_LITERAL("schema 1\n"
                                                   "provider a module=a { limits memory_pages=1 }\n"
                                                   "view main type=text text=\"\"\n"
                                                   "output view=main\n");
    int image;
    struct gb_schema_error error;
    CHECK(gb_declarations_prepare_file(&image, eager, 1 << 20, &error) == 0 &&
          gb_declarations_map_trusted(&sf_declarations, image, 1 << 20) == 0 && close(image) == 0);
    sf_behavior = SF_STALLED;
    r = sf_create();
    CHECK(gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &a) == 0 &&
          gb_scopes_progress(r, 1) == 0 && !r->global.cursor && gb_scopes_retire(&a) == 0 &&
          gb_scopes_progress(r, 1) == 0 && r->global.seed_blocker && !r->global.error &&
          !r->global.queued);
    CHECK(gb_scopes_progress(r, 1) == 0 && !r->global.seed_blocker && r->global.queued &&
          gb_scopes_progress(r, 1) == 0 && r->global.cursor == 1 &&
          gb_scopes_acquire(r, 0, (struct gb_scope_contexts){}, &b) == 0 &&
          a.instance != b.instance);
    sf_behavior = SF_NORMAL;
    CHECK(gb_scopes_retire(&a) == 0 && gb_scopes_release(&a) == 0 && gb_scopes_release(&b) == 0);
    sf_shutdown(&r);
    sf_budget.limit.instances = 0;
    r = sf_create();
    CHECK(gb_scopes_progress(r, 1) == 0);
    struct gb_scope_context_status failed_context;
    CHECK(gb_scopes_context_status(r, 0, &failed_context) == 0 && failed_context.error == -ENOSPC &&
          failed_context.error_provider == 0 && !failed_context.ready && !r->instance_count &&
          gb_scopes_wait_deadline(r, UINT64_MAX, &wake) == 0 && wake == UINT64_MAX);
    sf_shutdown(&r);
    gb_epoch_init(&sf_epochs, UINT64_MAX);
    r = sf_create();
    CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &context) == 0 && context == UINT64_MAX);
    rejected = 99;
    CHECK(gb_scopes_context_open(r, GB_SCOPE_OUTPUT, &rejected) == -EOVERFLOW && rejected == 99);
    sf_shutdown(&r);
    gb_declarations_destroy(&sf_declarations);
    g_cs_wrap_mode = CS_WRAP_NONE;
    puts("scope failures: allocation/duplication unwind, start fairness, queued deadline, cached "
         "failure, retirement backoff, exact quotas and 10000-context shutdown passed");
}

int main(int argc, char **argv)
{
    if (argc == 9 && strcmp(argv[4], "--workspace") == 0)
        return configured_workspace(argv);
    CHECK(argc == 1);
    run_configured_main();
    run_configured_block();
    run_configured_fault();
    run_configured_stream();
    run_provider_bus_clock();
    run_scopes_main();
    run_scopes_lifecycle();
    run_scopes_action();
    run_scopes_fault();
    return 0;
}
