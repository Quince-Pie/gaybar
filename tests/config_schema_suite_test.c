#include "config/export.h"
#include "config/glob.h"
#include "config/kdl.h"
#include "config/load.h"
#include "config/prepared.h"
#include "config/schema.h"
#include "config/service.h"
#include "config/service_wire.h"
#include "model/binding.h"
#include "model/model.h"
#include "module/model_writer.h"
#include "protocol/error.h"
#include "protocol/material.h"
#include "protocol/wallpaper.h"
#include "reactor/dispatch.h"
#include "scene/box.h"
#include "scene/box_style.h"
#include "scene/box_tree.h"
#include "scene/image.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/view.h"
#include "support.h"
#include "system/epoch.h"
#include "worker/runtime.h"
#include "worker/wire.h"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <locale.h>
#include <math.h>
#include <stdarg.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

/* ---- Linker --wrap hooks for fault-injection sections -------------------- */

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t width);
void *__real_realloc(void *old, size_t size);
void __real_free(void *p);
void __real_free_sized(void *p, size_t size);
int __real_memfd_create(const char *name, unsigned flags);
ssize_t __real_writev(int fd, const struct iovec *v, int n);
int __real_fcntl(int fd, int command, ...);
int __real_fstat(int fd, struct stat *info);
void *__real_mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t length);
int __real_gb_worker_start_configuration(struct gb_worker **worker, struct gb_reactor *reactor,
                                         uint64_t epoch, const char *path,
                                         const struct gb_preparer_limits *limits,
                                         uint64_t deadline);
int __real_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence);
int __real_gb_worker_invoke_resource(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, int fd, uint64_t deadline,
                                     uint64_t *sequence);
int __real_gb_worker_progress(struct gb_worker *worker);
int __real_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice);
int __real_gb_worker_abort(struct gb_worker *worker, int reason);
int __real_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd);
int __real_gb_declarations_map_trusted(struct gb_declarations **out, int fd, size_t budget);
int __real_gb_worker_destroy(struct gb_worker **worker);

static thread_local bool cs_hook_malloc, cs_hook_calloc, cs_fail_only;
static thread_local size_t cs_calls, cs_fail_at = SIZE_MAX, cs_live, cs_retained, cs_peak;
static thread_local size_t cs_max_live = 512;
static thread_local struct {
    void *pointer;
    size_t size;
} cs_allocs[512];

static thread_local bool cs_prep_publish_active, cs_prep_adopt_active;
static thread_local bool cs_short_writes, cs_interrupted, cs_zero_write;
static thread_local size_t cs_prep_calls, cs_prep_fail_at = SIZE_MAX, cs_mappings, cs_unmappings;

static bool cs_prep_fail(void)
{
    if (cs_prep_calls++ != cs_prep_fail_at)
        return false;
    errno = EIO;
    return true;
}

void *__wrap_malloc(size_t bytes);
void *__wrap_malloc(size_t bytes)
{
    if (cs_fail_only)
        return cs_calls++ == cs_fail_at ? nullptr : __real_malloc(bytes);
    if (!cs_hook_malloc)
        return __real_malloc(bytes);
    if (cs_calls++ == cs_fail_at)
        return nullptr;
    void *p = __real_malloc(bytes);
    CHECK(p && cs_live < cs_max_live && cs_live < sizeof(cs_allocs) / sizeof(*cs_allocs));
    cs_allocs[cs_live++] = (typeof(*cs_allocs)){p, bytes};
    cs_retained += bytes;
    if (cs_retained > cs_peak)
        cs_peak = cs_retained;
    return p;
}

void *__wrap_calloc(size_t n, size_t size);
void *__wrap_calloc(size_t n, size_t size)
{
    if (cs_prep_adopt_active)
        return cs_prep_fail() ? nullptr : __real_calloc(n, size);
    if (!cs_hook_calloc)
        return __real_calloc(n, size);
    size_t bytes;
    CHECK(!ckd_mul(&bytes, n, size));
    if (cs_calls++ == cs_fail_at)
        return nullptr;
    void *p = __real_calloc(n, size);
    CHECK(p && cs_live < cs_max_live && cs_live < sizeof(cs_allocs) / sizeof(*cs_allocs));
    cs_allocs[cs_live++] = (typeof(*cs_allocs)){p, bytes};
    cs_retained += bytes;
    if (cs_retained > cs_peak)
        cs_peak = cs_retained;
    return p;
}

void *__wrap_realloc(void *old, size_t bytes);
void *__wrap_realloc(void *old, size_t bytes)
{
    if (cs_fail_only)
        return cs_calls++ == cs_fail_at ? nullptr : __real_realloc(old, bytes);
    if (!cs_hook_malloc && !cs_hook_calloc)
        return __real_realloc(old, bytes);
    if (!old) {
        if (cs_calls++ == cs_fail_at)
            return nullptr;
        void *p = __real_realloc(nullptr, bytes);
        CHECK(p && cs_live < cs_max_live && cs_live < sizeof(cs_allocs) / sizeof(*cs_allocs));
        cs_allocs[cs_live++] = (typeof(*cs_allocs)){p, bytes};
        cs_retained += bytes;
        if (cs_retained > cs_peak)
            cs_peak = cs_retained;
        return p;
    }
    size_t i = 0;
    while (i < cs_live && cs_allocs[i].pointer != old)
        ++i;
    CHECK(i < cs_live);
    if (cs_calls++ == cs_fail_at)
        return nullptr;
    void *p = __real_realloc(old, bytes);
    CHECK(p);
    cs_retained = cs_retained - cs_allocs[i].size + bytes;
    cs_allocs[i] = (typeof(*cs_allocs)){p, bytes};
    if (cs_retained > cs_peak)
        cs_peak = cs_retained;
    return p;
}

void __wrap_free_sized(void *p, size_t bytes);
void __wrap_free_sized(void *p, size_t bytes)
{
    if (!p)
        return;
    if (cs_hook_malloc || cs_hook_calloc) {
        size_t i = 0;
        while (i < cs_live && cs_allocs[i].pointer != p)
            ++i;
        CHECK(i < cs_live && cs_allocs[i].size == bytes);
        cs_retained -= bytes;
        cs_allocs[i] = cs_allocs[--cs_live];
    }
    __real_free_sized(p, bytes);
}

int __wrap_memfd_create(const char *name, unsigned flags);
int __wrap_memfd_create(const char *name, unsigned flags)
{
    if (cs_prep_publish_active && cs_prep_fail())
        return -1;
    return __real_memfd_create(name, flags);
}

ssize_t __wrap_writev(int fd, const struct iovec *v, int n);
ssize_t __wrap_writev(int fd, const struct iovec *v, int n)
{
    if (!cs_prep_publish_active)
        return __real_writev(fd, v, n);
    if (cs_prep_fail())
        return -1;
    if (cs_zero_write) {
        cs_zero_write = false;
        return 0;
    }
    if (cs_short_writes && !cs_interrupted) {
        cs_interrupted = true;
        errno = EINTR;
        return -1;
    }
    if (!cs_short_writes)
        return __real_writev(fd, v, n);
    struct iovec short_vectors[2];
    short_vectors[0] = v[0];
    if (v[0].iov_len > 7) {
        short_vectors[0].iov_len = 7;
        n = 1;
    } else if (n > 1) {
        short_vectors[1] = v[1];
        if (short_vectors[1].iov_len > 3)
            short_vectors[1].iov_len = 3;
        n = 2;
    }
    return __real_writev(fd, short_vectors, n);
}

int __wrap_fcntl(int fd, int command, ...);
int __wrap_fcntl(int fd, int command, ...)
{
    unsigned long arg = 0;
    va_list args;
    va_start(args, command);
    arg = va_arg(args, unsigned long);
    va_end(args);
    if ((cs_prep_publish_active || cs_prep_adopt_active) && cs_prep_fail())
        return -1;
    return __real_fcntl(fd, command, arg);
}

int __wrap_fstat(int fd, struct stat *info);
int __wrap_fstat(int fd, struct stat *info)
{
    if (cs_prep_adopt_active && cs_prep_fail())
        return -1;
    return __real_fstat(fd, info);
}

void *__wrap_mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset);
void *__wrap_mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset)
{
    if (!cs_prep_adopt_active)
        return __real_mmap(address, length, protection, flags, fd, offset);
    if (cs_prep_fail())
        return MAP_FAILED;
    void *p = __real_mmap(address, length, protection, flags, fd, offset);
    if (p != MAP_FAILED)
        ++cs_mappings;
    return p;
}

int __wrap_munmap(void *address, size_t length);
int __wrap_munmap(void *address, size_t length)
{
    if (cs_prep_adopt_active)
        ++cs_unmappings;
    return __real_munmap(address, length);
}

static thread_local bool cs_svc_fault_active;
static struct gb_worker_notice cs_notices[8];
static unsigned cs_head, cs_count, cs_aborts, cs_takes;
static int cs_resource = -1, cs_adoption_error, cs_start_error;
static bool cs_partial_start;

int __wrap_gb_worker_start_configuration(struct gb_worker **worker, struct gb_reactor *reactor,
                                         uint64_t epoch, const char *path,
                                         const struct gb_preparer_limits *limits,
                                         uint64_t deadline);
int __wrap_gb_worker_start_configuration(struct gb_worker **worker, struct gb_reactor *reactor,
                                         uint64_t epoch, const char *path,
                                         const struct gb_preparer_limits *limits, uint64_t deadline)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_start_configuration(worker, reactor, epoch, path, limits, deadline);
    CHECK(reactor && epoch && path && limits && deadline);
    *worker = !cs_start_error || cs_partial_start ? (void *)cs_notices : nullptr;
    return cs_start_error;
}

int __wrap_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence);
int __wrap_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_invoke_borrowed(worker, prefix, prefix_length, body, body_length,
                                                deadline, sequence);
    CHECK(worker && prefix && prefix_length == GB_CONFIGURATION_PREFIX && deadline && sequence);
    (void)body;
    (void)body_length;
    *sequence = 9;
    return 0;
}

int __wrap_gb_worker_invoke_resource(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, int fd, uint64_t deadline,
                                     uint64_t *sequence);
int __wrap_gb_worker_invoke_resource(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, int fd, uint64_t deadline,
                                     uint64_t *sequence)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_invoke_resource(worker, prefix, prefix_length, fd, deadline,
                                                sequence);
    CHECK(worker && prefix && prefix_length == GB_CONFIGURATION_PREFIX && fd >= 0 && deadline &&
          sequence);
    *sequence = 9;
    return 0;
}

int __wrap_gb_worker_progress(struct gb_worker *worker);
int __wrap_gb_worker_progress(struct gb_worker *worker)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_progress(worker);
    CHECK(worker);
    return 0;
}

int __wrap_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice);
int __wrap_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_next(worker, notice);
    CHECK(worker);
    if (cs_head == cs_count)
        return 0;
    *notice = cs_notices[cs_head++];
    return 1;
}

int __wrap_gb_worker_abort(struct gb_worker *worker, int reason);
int __wrap_gb_worker_abort(struct gb_worker *worker, int reason)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_abort(worker, reason);
    CHECK(worker && reason < 0);
    ++cs_aborts;
    return 0;
}

int __wrap_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd);
int __wrap_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_take_resource(worker, sequence, fd);
    CHECK(worker && sequence == 9 && cs_resource >= 0);
    ++cs_takes;
    *fd = cs_resource;
    cs_resource = -1;
    return 0;
}

int __wrap_gb_declarations_map_trusted(struct gb_declarations **out, int fd, size_t budget);
int __wrap_gb_declarations_map_trusted(struct gb_declarations **out, int fd, size_t budget)
{
    if (cs_svc_fault_active && cs_adoption_error) {
        *out = nullptr;
        return cs_adoption_error;
    }
    return __real_gb_declarations_map_trusted(out, fd, budget);
}

int __wrap_gb_worker_destroy(struct gb_worker **worker);
int __wrap_gb_worker_destroy(struct gb_worker **worker)
{
    if (!cs_svc_fault_active)
        return __real_gb_worker_destroy(worker);
    CHECK(*worker);
    *worker = nullptr;
    return 0;
}

static unsigned open_descriptor_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    CHECK(closedir(d) == 0);
    return n;
}

/* ---- KDL reader and canonical configuration image ------------------------ */

static struct gb_bytes source_bytes(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}
static uint32_t config_key(const struct gb_config *c, uint32_t parent, const char *name)
{
    uint32_t id;
    CHECK(!gb_config_find(c, parent, source_bytes(name), &id));
    return id;
}
static uint64_t kdl_rng_state = UINT64_C(0xd195e72b43ac6f09);
static uint32_t kdl_rng_u32(void)
{
    kdl_rng_state ^= kdl_rng_state >> 12;
    kdl_rng_state ^= kdl_rng_state << 25;
    kdl_rng_state ^= kdl_rng_state >> 27;
    return (uint32_t)((kdl_rng_state * UINT64_C(2685821657736338717)) >> 32);
}

static void test_kdl(void)
{
    const char *seeds[] = {
        ("node key=(date)invalid key=18446744073709551616 /- key=ignored key=new { nested 0x10 "
         "-0b11 #null }\n"),
        "raw ##\"literal \\n and #\"##; name \"a\\u{0}b\"",
        "/- gone { /- skip { extra }; child { grand } }; keep 1_0",
        "multi \"\"\"\n    left\n      right\n    \"\"\"",
    };
    struct gb_schema_error error;
    struct gb_config_image image = {};
    for (size_t i = 0; i < sizeof(seeds) / sizeof(*seeds); ++i) {
        CHECK(!gb_kdl_config(source_bytes(seeds[i]), 1 << 20, &image, &error));
        struct gb_config cfg;
        CHECK(!gb_config_open(&cfg, (struct gb_bytes){image.data, image.length}, nullptr));
        struct gb_config_value v;
        if (i == 0) {
            uint32_t node = config_key(&cfg, 0, "node");
            CHECK(!gb_config_get(&cfg, config_key(&cfg, node, "key"), &v) && v.text.length == 3 &&
                  !memcmp(v.text.data, "new", 3));
            CHECK(!gb_config_get(&cfg, config_key(&cfg, node, "nested"), &v) &&
                  v.kind == GB_CONFIG_ARRAY && v.children.count == 3);
            CHECK(!gb_config_get(&cfg, v.children.first + 2, &v) && v.kind == GB_CONFIG_NULL);
        } else if (i == 1) {
            CHECK(!gb_config_get(&cfg, config_key(&cfg, 0, "name"), &v) && v.text.length == 3 &&
                  !memcmp(v.text.data, "a\0b", 3));
        } else if (i == 2) {
            CHECK(cfg.count == 2 && !gb_config_get(&cfg, config_key(&cfg, 0, "keep"), &v) &&
                  v.bits == 10);
        } else {
            CHECK(!gb_config_get(&cfg, config_key(&cfg, 0, "multi"), &v) && v.text.length == 12 &&
                  !memcmp(v.text.data, "left\n  right", 12));
        }
        gb_config_image_free(&image);
    }
    const char *invalid[] = {"n x=1 { x 2 }",
                             "n /- { x } value",
                             "n 1x",
                             "n {",
                             "n /- /- x",
                             "n {} {}",
                             "n #false true",
                             "n #\"raw",
                             "n (date)\"2025-02-29\"",
                             "x\\n=1",
                             "/- hidden { n 0xg }",
                             "n \"\\u{d800}\"",
                             "// bad\x7f",
                             "n '\xff'"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        CHECK(gb_kdl_config(source_bytes(invalid[i]), 1 << 20, &image, &error) < 0 && !image.data &&
              error.start <= error.end && error.end <= strlen(invalid[i]));
    }
    for (unsigned i = 0; i < 6000; ++i) {
        const char *seed = seeds[kdl_rng_u32() % 4];
        uint8_t input[128];
        uint32_t n = (uint32_t)strlen(seed);
        memcpy(input, seed, n);
        input[kdl_rng_u32() % n] = (uint8_t)kdl_rng_u32();
        int r = gb_kdl_config((struct gb_bytes){input, n}, 1 << 20, &image, &error);
        if (r < 0)
            CHECK(!image.data && error.start <= error.end && error.end <= n);
        else {
            struct gb_config cfg;
            CHECK(!gb_config_open(&cfg, (struct gb_bytes){image.data, image.length}, nullptr));
            gb_config_image_free(&image);
        }
    }
}

/* ---- 2. Unicode nonbacktracking globs ------------------------------------ */

static struct gb_globs *glob_set;
static struct gb_glob_workspace *glob_ws;

static uint32_t glob_add(const char *pattern)
{
    uint32_t id;
    struct gb_glob_error error;
    int r = gb_globs_add(&glob_set,
                         (struct gb_bytes){(const uint8_t *)pattern, (uint32_t)strlen(pattern)},
                         1 << 26, &id, &error);
    CHECK(!r);
    return id;
}

static bool glob_match(uint32_t id, const char *text)
{
    struct gb_glob_text prepared;
    CHECK(gb_glob_text_prepare(&prepared,
                               (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)},
                               nullptr) == 0);
    bool matches;
    CHECK(gb_globs_match(glob_set, id, &prepared, &glob_ws, 1 << 26, &matches) == 0);
    return matches;
}

static bool glob_oracle(const char *p, const char *s)
{
    size_t pn = strlen(p), sn = strlen(s);
    CHECK(pn < 8 && sn < 8);
    bool states[8][8] = {};
    states[0][0] = true;
    for (size_t i = 0; i < pn; ++i)
        for (size_t j = 0; j <= sn; ++j) {
            if (p[i] == '*') {
                states[i + 1][j] |= states[i][j];
                if (j)
                    states[i + 1][j] |= states[i + 1][j - 1];
            } else if (j < sn && (p[i] == '?' || p[i] == s[j]))
                states[i + 1][j + 1] |= states[i][j];
        }
    return states[pn][sn];
}

static void test_globs(void)
{
    locale_t locale = newlocale(LC_ALL_MASK, "C.UTF-8", (locale_t)0);
    CHECK(locale);
    locale_t previous = uselocale(locale);
    CHECK(previous);
    const char *patterns[] = {"",        "*",      "***",  "DP-*",  "HDMI-A-?", "[a-zA-Z0-9]*",
                              "[!a-c]x", "[^a]",   "[]a]", "[-a]",  "[a-]",     "[a-fd-z]",
                              "é?*",     "[α-ω]*", "\\*",  "a\\?b", "[\\]a]",   "*a*b*a*"};
    const char *texts[] = {"",  "DP-1", "HDMI-A-2", "a",   "ax",    "dx", "Zhello", "9x",
                           "-", "]",    "éλ",       "é💫", "λtext", "*",  "a?b",    "abababa"};
    for (size_t i = 0; i < sizeof(patterns) / sizeof(*patterns); ++i) {
        uint32_t id = glob_add(patterns[i]);
        for (size_t j = 0; j < sizeof(texts) / sizeof(*texts); ++j) {
            bool expected = !strcmp(patterns[i], "[α-ω]*") ? !strcmp(texts[j], "λtext")
                                                           : fnmatch(patterns[i], texts[j], 0) == 0;
            CHECK(glob_match(id, texts[j]) == expected);
        }
    }
    CHECK(uselocale(previous) && (freelocale(locale), true));
    uint32_t greek = glob_add("[α-ω]");
    CHECK(glob_match(greek, "α") && glob_match(greek, "ω") && glob_match(greek, "λ") &&
          !glob_match(greek, "ΐ") && !glob_match(greek, "ϊ") && !glob_match(greek, "é"));
    uint32_t literal = glob_add("DP-1"), universal = glob_add("****"), pattern = glob_add("DP-?");
    enum gb_glob_kind kind;
    CHECK(gb_globs_kind(glob_set, literal, &kind) == 0 && kind == GB_GLOB_LITERAL);
    CHECK(gb_globs_kind(glob_set, universal, &kind) == 0 && kind == GB_GLOB_UNIVERSAL);
    CHECK(gb_globs_kind(glob_set, pattern, &kind) == 0 && kind == GB_GLOB_PATTERN);
    uint32_t before = gb_globs_count(glob_set), id = 123;
    const char *invalid[] = {"[", "[]", "[z-a]", "a\\", "[[:alpha:]]", "\xff"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        struct gb_glob_error error;
        CHECK(gb_globs_add(
                  &glob_set,
                  (struct gb_bytes){(const uint8_t *)invalid[i], (uint32_t)strlen(invalid[i])},
                  1 << 26, &id, &error) < 0);
        CHECK(id == 123 && gb_globs_count(glob_set) == before && glob_match(literal, "DP-1"));
    }
    CHECK(gb_globs_add(&glob_set, GB_BYTES_LITERAL("other"), 1, &id, nullptr) == -ENOSPC &&
          id == 123);
    struct gb_glob_text prepared;
    CHECK(gb_glob_text_prepare(&prepared, GB_BYTES_LITERAL("DP-1"), nullptr) == 0);
    struct gb_glob_text held = prepared;
    CHECK(gb_glob_text_prepare(&prepared, (struct gb_bytes){(const uint8_t *)"\xff", 1}, nullptr) ==
          -EILSEQ);
    CHECK(prepared.bytes.data == held.bytes.data && prepared.bytes.length == held.bytes.length);
    bool result = true;
    CHECK(gb_globs_match(glob_set, pattern, &prepared, &glob_ws, 1, &result) == -ENOSPC && result);

    const char alphabet[] = "ab?*";
    char pat[8], txt[8];
    for (unsigned length = 0; length <= 6; ++length) {
        unsigned count = 1u << (2 * length);
        for (unsigned value = 0; value < count; ++value) {
            unsigned code = value;
            for (unsigned i = 0; i < length; ++i) {
                pat[i] = alphabet[code % 4];
                code /= 4;
            }
            pat[length] = 0;
            uint32_t pid = glob_add(pat);
            for (unsigned n = 0; n <= 4; ++n)
                for (unsigned bits = 0; bits < (1u << n); ++bits) {
                    for (unsigned i = 0; i < n; ++i)
                        txt[i] = (bits & (1u << i)) ? 'a' : 'b';
                    txt[n] = 0;
                    CHECK(glob_match(pid, txt) == glob_oracle(pat, txt));
                }
        }
    }

    char long_pattern[1026], long_text[1025];
    for (unsigned i = 0; i < 512; ++i) {
        long_pattern[i * 2] = '*';
        long_pattern[i * 2 + 1] = 'a';
    }
    long_pattern[1024] = 'b';
    long_pattern[1025] = 0;
    memset(long_text, 'a', 1024);
    long_text[1024] = 0;
    id = glob_add(long_pattern);
    CHECK(!glob_match(id, long_text));
    gb_glob_workspace_destroy(&glob_ws);
    gb_globs_destroy(&glob_set);
    CHECK(!glob_ws && !glob_set);
}

/* ---- 3. Schema compiler, cascade, plans, actions & allocation faults ----- */

static struct gb_config_image sc_input;
static struct gb_config sc_view;

static int sc_compile(const char *source, struct gb_declarations **out,
                      struct gb_schema_error *error)
{
    gb_config_image_free(&sc_input);
    struct gb_schema_error syntax;
    CHECK(gb_kdl_config((struct gb_bytes){(const uint8_t *)source, (uint32_t)strlen(source)},
                        1 << 28, &sc_input, &syntax) == 0);
    CHECK(gb_config_open(&sc_view, (struct gb_bytes){sc_input.data, sc_input.length}, nullptr) ==
          0);
    return gb_declarations_compile(out, &sc_view, 1 << 28, error);
}

static void sc_invariants(const struct gb_declarations *d)
{
    uint32_t providers = gb_declarations_provider_count(d), total = 0;
    bool *provider_seen = calloc(providers ? providers : 1, sizeof(*provider_seen));
    CHECK(provider_seen);
    for (unsigned scope = 0; scope < 3; ++scope)
        for (unsigned start = 0; start < 2; ++start) {
            const uint32_t *ids;
            uint32_t count;
            CHECK(gb_declarations_provider_bucket(d, (enum gb_provider_scope)scope,
                                                  (enum gb_provider_start)start, &ids,
                                                  &count) == 0);
            for (uint32_t i = 0; i < count; ++i) {
                CHECK(ids[i] < providers && !provider_seen[ids[i]] && (!i || ids[i - 1] < ids[i]));
                const struct gb_decl_provider *p = gb_declarations_provider(d, ids[i]);
                CHECK(p->scope == scope && p->start == start);
                provider_seen[ids[i]] = true;
                ++total;
            }
        }
    CHECK(total == providers);
    free(provider_seen);
    uint32_t n = gb_declarations_node_count(d), v = gb_declarations_view_count(d);
    uint32_t *position = malloc((size_t)n * sizeof(*position)),
             *dependencies = malloc((size_t)v * sizeof(*dependencies));
    bool *seen = calloc(n, sizeof(*seen));
    CHECK(position && dependencies && seen);
    for (uint32_t i = 0; i < n; ++i)
        position[i] = UINT32_MAX;
    for (uint32_t i = 0; i < v; ++i)
        dependencies[i] = UINT32_MAX;
    const uint32_t *order = gb_declarations_reduction(d),
                   *topology = gb_declarations_dependencies(d);
    for (uint32_t i = 0; i < n; ++i) {
        CHECK(order[i] < n && position[order[i]] == UINT32_MAX);
        position[order[i]] = i;
    }
    for (uint32_t i = 0; i < v; ++i) {
        CHECK(topology[i] < v && dependencies[topology[i]] == UINT32_MAX);
        dependencies[topology[i]] = i;
    }
    uint32_t end = 0;
    for (uint32_t definition = 0; definition < v; ++definition) {
        const struct gb_decl_view *t = gb_declarations_view(d, definition);
        CHECK(t && t->first == end && t->root == t->first && t->count);
        end += t->count;
        seen[t->root] = true;
        for (uint32_t i = t->first; i < end; ++i) {
            const struct gb_decl_node *node = gb_declarations_node(d, i);
            CHECK(node && node->subtree_end > i && node->subtree_end <= end);
            CHECK(i == t->root ? node->parent == GB_SCHEMA_NONE
                               : node->parent >= t->first && node->parent < i);
            uint32_t count = node->kind <= GB_VIEW_POPUP    ? node->children.count
                             : node->kind == GB_VIEW_REPEAT ? 1
                                                            : 0;
            uint32_t boundary = i + 1;
            for (uint32_t j = 0; j < count; ++j) {
                uint32_t child;
                CHECK(gb_declarations_child(d, i, j, &child) == 0 && child == boundary &&
                      child < n && !seen[child]);
                const struct gb_decl_node *c = gb_declarations_node(d, child);
                CHECK(c->parent == i && position[child] < position[i]);
                boundary = c->subtree_end;
                seen[child] = true;
            }
            CHECK(boundary == node->subtree_end);
            if (node->kind == GB_VIEW_REFERENCE)
                CHECK(node->reference.view < v &&
                      dependencies[node->reference.view] < dependencies[definition]);
        }
    }
    CHECK(end == n);
    for (uint32_t i = 0; i < n; ++i)
        CHECK(seen[i]);
    free(seen);
    free(position);
    free(dependencies);
}

static void sc_cascade(void)
{
    const char source[] =
        "schema 1\n"
        "runtime module_abi=15 renderer=skia-software-sdr\n"
        "theme font_size=13.0\n"
        "provider cpu module=bundle:cpu.wasm scope=global {\n"
        "    config interval=\"1s\"\n"
        "    grants { stats kind=snapshot { config path=\"/proc/stat\" max_bytes=\"1MiB\" } }\n"
        "}\n"
        "view main layout=row {\n"
        "    text format=\"{busy:.1%}\" { source provider=cpu table=cpu "
        "row=\"18446744073709551615\" }\n"
        "    use status\n"
        "}\n"
        "view status type=text text=ready\n"
        "output view=main height=30.0 ui_scale=auto {\n"
        "    match name=\"*\"\n"
        "    style background=\"#000000\"\n"
        "}\n"
        "output height=40.0 ui_scale=2.0 {\n"
        "    match name=DP-1 description=\"*\"\n"
        "    style font_size=18.0\n"
        "}\n"
        "output height=35.0 ui_scale=1.25 configure_timeout=\"3s\" {\n"
        "    match name=DP-*\n"
        "    autohide hide_delay=\"500ms\"\n"
        "}\n"
        "output height=31.0 { autohide enabled=#true reveal_delay=\"80ms\" }\n"
        "output width=900.0 configure_timeout=\"0ms\" {\n"
        "    match name=DP-1\n"
        "    margin 1 2 3 4\n"
        "    autohide hide_delay=\"900ms\"\n"
        "}\n"
        "output height=41.0 {\n"
        "    match name=DP-1\n"
        "    style opacity=0.8\n"
        "}\n"
        "output bar=secondary view=status edge=bottom height=20.0 { match name=DP-1 }\n";
    struct gb_declarations *d;
    struct gb_schema_error error;
    CHECK(sc_compile(source, &d, &error) == 0);
    sc_invariants(d);
    CHECK(gb_declarations_provider_count(d) == 1 && gb_declarations_view_count(d) == 2 &&
          gb_declarations_node_count(d) == 4);
    const struct gb_decl_output *exact = gb_declarations_output(d, 1);
    CHECK(exact->specificity == 2 && exact->patterns[1] == GB_SCHEMA_NONE);
    struct gb_output_identity output = {.name = GB_BYTES_LITERAL("DP-1"),
                                        .description = GB_BYTES_LITERAL("display")};
    struct gb_glob_workspace *workspace = nullptr;
    struct gb_output_effective effective = {};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &output, &workspace, 1 << 20,
                                  &effective) == 0);
    CHECK(effective.owner == d && effective.height == 41 && effective.width == 900 &&
          effective.view == 0 && effective.ui_scale == 240 &&
          effective.winners[GB_WIN_UI_SCALE] == 1);
    CHECK(effective.autohide_enabled && effective.reveal_ns == 80'000'000 &&
          effective.hide_ns == 900'000'000);
    CHECK(!effective.configure_timeout_ns && effective.winners[GB_WIN_CONFIGURE_TIMEOUT] == 4);
    CHECK(effective.winners[GB_WIN_HEIGHT] == 5 && effective.winners[GB_WIN_WIDTH] == 4 &&
          effective.winners[GB_WIN_AUTOHIDE] == 3 && effective.winners[GB_WIN_HIDE_DELAY] == 4);
    CHECK(effective.style_count == 4 && effective.styles[0].rule == GB_SCHEMA_NONE &&
          effective.styles[1].rule == 0 && effective.styles[2].rule == 1 &&
          effective.styles[3].rule == 5);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(effective.margin[i] == i + 1);
    struct gb_style_declaration *held = effective.styles;
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("missing"), &output, &workspace, 1 << 20,
                                  &effective) == -ENOENT &&
          effective.styles == held && effective.height == 41);
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &output, &workspace, 1,
                                  &effective) == -ENOSPC &&
          effective.styles == held);
    output.name = GB_BYTES_LITERAL("DP-2");
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &output, &workspace, 1 << 20,
                                  &effective) == 0 &&
          effective.height == 35 && effective.hide_ns == 500'000'000 &&
          effective.style_count == 2 && effective.ui_scale == 150 &&
          effective.winners[GB_WIN_UI_SCALE] == 2);
    CHECK(effective.configure_timeout_ns == 3'000'000'000 &&
          effective.winners[GB_WIN_CONFIGURE_TIMEOUT] == 2);
    output.name = GB_BYTES_LITERAL("DP-1");
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("secondary"), &output, &workspace, 1 << 20,
                                  &effective) == 0 &&
          effective.height == 20 && effective.edge == GB_EDGE_BOTTOM && effective.view == 1 &&
          effective.ui_scale == 0 && effective.winners[GB_WIN_UI_SCALE] == GB_SCHEMA_NONE);
    CHECK(effective.configure_timeout_ns == 10'000'000'000 &&
          effective.winners[GB_WIN_CONFIGURE_TIMEOUT] == GB_SCHEMA_NONE);
    gb_output_effective_destroy(&effective);
    gb_glob_workspace_destroy(&workspace);
    gb_declarations_destroy(&d);
    gb_config_image_free(&sc_input);
}

static void sc_glass(void)
{
    struct gb_bytes source = GB_BYTES_LITERAL(
        "schema 1\nview main layout=row { text Glass }\n"
        "output view=main { glass style=clear appearance=dark active=#false "
        "radius=3.5 backdrop=wallpaper popup_backdrop=live spacing=32 tint_amount=0.375 "
        "interactive=#true { "
        "elements { - -1.5 2 10 8; - 0 0 0 1; - 12 2 10 8 } } }\n"
        "output { match name=comp; glass style=regular appearance=light "
        "backdrop=compositor popup_backdrop=compositor elements=view spacing=24 tint_amount=1 }\n"
        "output { match name=default_style; glass backdrop=wallpaper }\n"
        "output { match name=auto_bar; glass style=regular tint_amount=0 }\n"
        "output { match name=controls; glass appearance=dark interactive=view radius=0 }\n"
        "output { match name=both; glass interactive=view elements=view popup_backdrop=auto "
        "spacing=19 }\n"
        "output { match name=off; glass none }\n");
    struct gb_schema_error error;
    int fd = -1;
    CHECK(!gb_declarations_prepare_file(&fd, source, 1 << 20, &error));
    struct gb_declarations *d = nullptr;
    CHECK(!gb_declarations_map_trusted(&d, fd, 1 << 20) && !close(fd));
    struct gb_glob_workspace *workspace = nullptr;
    struct gb_output_effective e = {};
    struct gb_output_identity id = {.name = GB_BYTES_LITERAL("DP-1")};
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e));
    CHECK(e.glass.kind == GB_MATERIAL_CLEAR_DARK_INACTIVE && e.glass.radius == 3.5f &&
          e.glass.tint_amount == 0.375f && e.glass_interactive &&
          e.popup_backdrop == GB_POPUP_BACKDROP_LIVE &&
          e.glass_backdrop == GB_GLASS_BACKDROP_WALLPAPER);
    CHECK(e.glass_elements.length == 80 && !memcmp(e.glass_elements.data, "GGE1", 4) &&
          gb_get_u32(e.glass_elements.data + 4) == 2 && gb_material_group_valid(e.glass_elements) &&
          gb_material_spacing(e.glass_elements) == 32.0);
    const double coordinates[] = {32, -1.5, 2, 10, 8, 12, 2, 10, 8};
    CHECK(!memcmp(e.glass_elements.data + 8, coordinates, sizeof(coordinates)));

    id.name = GB_BYTES_LITERAL("comp");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass.kind == GB_MATERIAL_REGULAR_LIGHT && e.glass.radius == -1.0f &&
          e.glass.tint_amount == 1.f && !e.glass_interactive &&
          e.popup_backdrop == GB_POPUP_BACKDROP_COMPOSITOR &&
          e.glass_backdrop == GB_GLASS_BACKDROP_COMPOSITOR && e.glass_elements.length == 16 &&
          !memcmp(e.glass_elements.data, "GBV1", 4) && gb_get_u32(e.glass_elements.data + 4) == 0 &&
          gb_material_group_valid(e.glass_elements) &&
          gb_material_spacing(e.glass_elements) == 24.0);

    id.name = GB_BYTES_LITERAL("default_style");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass.kind == GB_MATERIAL_REGULAR_LIGHT && e.glass.tint_amount == 0.5f &&
          !e.glass_interactive && e.glass_backdrop == GB_GLASS_BACKDROP_WALLPAPER &&
          !e.glass_elements.length);

    id.name = GB_BYTES_LITERAL("auto_bar");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass.kind == GB_MATERIAL_REGULAR_LIGHT && e.glass_backdrop == GB_GLASS_BACKDROP_AUTO &&
          e.glass.tint_amount == 0.f && !e.glass_interactive &&
          e.popup_backdrop == GB_POPUP_BACKDROP_AUTO && !e.glass_elements.length);

    id.name = GB_BYTES_LITERAL("controls");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass.kind == GB_MATERIAL_REGULAR_DARK && e.glass.radius == 0.f &&
          e.glass_interactive && gb_material_controls(e.glass_elements) &&
          gb_material_group_valid(e.glass_elements) && !gb_material_view(e.glass_elements) &&
          gb_material_uses_view(e.glass_elements));
    id.name = GB_BYTES_LITERAL("both");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass_interactive && gb_material_view(e.glass_elements) &&
          !gb_material_controls(e.glass_elements) && gb_material_spacing(e.glass_elements) == 19.);
    id.name = GB_BYTES_LITERAL("off");
    CHECK(!gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &workspace, 1 << 20, &e) &&
          e.glass.kind == GB_MATERIAL_NONE && e.glass_backdrop == GB_GLASS_BACKDROP_AUTO &&
          e.glass.tint_amount == 0.f && !e.glass_interactive &&
          e.popup_backdrop == GB_POPUP_BACKDROP_AUTO && !e.glass_elements.length);
    gb_output_effective_destroy(&e);
    gb_glob_workspace_destroy(&workspace);
    gb_declarations_destroy(&d);
}

static void sc_invalid(void)
{
    const char *sources[] = {
        "schema 1\nwallpaper { output \"*\" { image \"A.png\"; transition tint_amount=1.1 } }\n",
        "schema 1\nwallpaper { output \"*\" { image \"A.png\"; transition tint_amount=#inf } }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass spacing=40 }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass active=yes }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass tint_amount=-0.01 }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass tint_amount=1.01 }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass tint_amount=#nan }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass tint_amount=light }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass popup_backdrop=blur }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=none "
        "popup_backdrop=live }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass interactive=1 }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass interactive=unknown }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass interactive=view spacing=8 "
        "}\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=none "
        "interactive=view }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass interactive=view { "
        "elements { - 0 0 40 40 } } }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=none tint_amount=0 "
        "}\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=none "
        "interactive=#true }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=regular "
        "backdrop=\"panel.png\" }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=none "
        "backdrop=compositor }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass style=regular "
        "backdrop=bogus }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass { elements { - 1 2 3 } } "
        "}\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass { elements { - 1 2 -3 4 } "
        "} }\n",
        "schema 1\nview a layout=row { text ok }\noutput view=a { glass { elements { - 1 #inf 3 4 "
        "} } }\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a configure_timeout=\"5ticks\"\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a configure_timeout=-1\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a render_node=relative\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a sample_node=4\n",
        "schema 2\n"
        "view a type=text text=\"\"\n"
        "output view=a\n",
        "schema 1\n"
        "runtime module_abi=1\n"
        "view a type=text text=\"\"\n"
        "output view=a\n",
        "schema 1\n"
        "view a use=b\n"
        "view b use=a\n"
        "output view=a\n",
        "schema 1\n"
        "view a use=missing\n"
        "output view=a\n",
        "schema 1\n"
        "view a type=provider provider=missing\n"
        "output view=a\n",
        "schema 1\n"
        "view a layout=row {\n"
        "    text ok\n"
        "    text bad { (array)child }\n"
        "}\n"
        "output view=a\n",
        "schema 1\n"
        "view a type=text { parts { - column=x } }\n"
        "output view=a\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a { match name=\"[z-a]\" }\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a height=#nan\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a scale=0\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a ui_scale=bogus\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a ui_scale=0.1\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a ui_scale=32.0\n",
        "schema 1\n"
        "view a type=text text=\"\"\n"
        "output view=a ui_scale=#nan\n",
        "schema 1\n"
        "runtime renderer=skia-software-sdr\n"
        "view a type=text text=\"\"\n"
        "output view=a color_policy=hdr-managed\n"};
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); ++i) {
        struct gb_declarations *d;
        struct gb_schema_error error;
        int r = sc_compile(sources[i], &d, &error);
        CHECK(r < 0 && !d && error.error == r && error.start <= error.end &&
              error.end <= strlen(sources[i]) && error.message[0]);
    }
    gb_config_image_free(&sc_input);
}

static void sc_deep_and_rows(void)
{
    char *source = nullptr;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    fputs("schema 1\n"
          "view deep layout=row {\n",
          f);
    for (unsigned i = 0; i < 20000; ++i)
        fputs("column {", f);
    fputs("text leaf", f);
    for (unsigned i = 0; i < 20000; ++i)
        fputs("}", f);
    fputs("}\n"
          "output view=deep\n",
          f);
    CHECK(fclose(f) == 0);
    struct gb_declarations *d;
    struct gb_schema_error error;
    CHECK(sc_compile(source, &d, &error) == 0 && gb_declarations_node_count(d) == 20002);
    sc_invariants(d);
    gb_declarations_destroy(&d);
    free(source);

    f = open_memstream(&source, &length);
    CHECK(f);
    fputs("schema 1\n", f);
    for (unsigned i = 0; i < 20000; ++i) {
        fprintf(f, "view t%05u ", i);
        if (i + 1 < 20000)
            fprintf(f, "use=t%05u\n", i + 1);
        else
            fputs("type=text text=leaf\n", f);
    }
    fputs("output view=t00000\n", f);
    CHECK(fclose(f) == 0);
    CHECK(sc_compile(source, &d, &error) == 0 && gb_declarations_view_count(d) == 20000);
    sc_invariants(d);
    const uint32_t *order = gb_declarations_dependencies(d);
    CHECK(order[0] == 19999 && order[19999] == 0);
    gb_declarations_destroy(&d);
    gb_config_image_free(&sc_input);
    free(source);

    const char prefix[] = "schema 1\n"
                          "provider p module=p.wasm\n"
                          "view cell type=text {\n"
                          "    source provider=p table=rows row=current\n"
                          "    parts { - column=name }\n"
                          "}\n"
                          "view alias use=cell\n"
                          "view main type=repeat {\n"
                          "    source provider=p table=rows\n"
                          "    row { use alias }\n"
                          "}\n"
                          "output view=";
    char row_src[sizeof(prefix) + 32];
    snprintf(row_src, sizeof(row_src), "%smain\n", prefix);
    CHECK(sc_compile(row_src, &d, &error) == 0);
    sc_invariants(d);
    CHECK(gb_declarations_view(d, 0)->requires_row && gb_declarations_view(d, 1)->requires_row &&
          !gb_declarations_view(d, 2)->requires_row);
    gb_declarations_destroy(&d);
    snprintf(row_src, sizeof(row_src), "%salias\n", prefix);
    CHECK(sc_compile(row_src, &d, &error) == -EINVAL && !d && strstr(error.message, "repeat-row"));
    gb_config_image_free(&sc_input);
}

static void sc_popups_when_and_streams(void)
{
    const char valid5[] =
        "schema 1\n"
        "provider tray module=tray.wasm\n"
        "view menu type=repeat {\n"
        "    source provider=tray table=menu_items\n"
        "    text {\n"
        "        source provider=tray table=menu_items row=current\n"
        "        parts { - column=display_label }\n"
        "        actions {\n"
        "            click provider=tray action=menu-click close_popup=closes_menu {\n"
        "                source provider=tray table=menu_items row=current\n"
        "                when field=enabled\n"
        "                args { id @row_id=#true }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view item type=image {\n"
        "    source provider=tray table=items row=current\n"
        "    config column=icon\n"
        "    actions {\n"
        "        primary-press {\n"
        "            - popup=menu row=current {\n"
        "                when field=primary_opens_menu { source provider=tray table=items "
        "row=current }\n"
        "                on_open provider=tray action=menu-open {\n"
        "                    source provider=tray table=items row=current\n"
        "                    args {\n"
        "                        x @event=screen_x\n"
        "                        token @event=activation_token\n"
        "                    }\n"
        "                }\n"
        "                on_close provider=tray action=menu-close {\n"
        "                    source provider=tray table=items row=current\n"
        "                    args { id @row_id=#true }\n"
        "                }\n"
        "                open_while field=open { source provider=tray table=menu row=0 }\n"
        "            }\n"
        "        }\n"
        "        click {\n"
        "            - provider=tray action=activate {\n"
        "                source provider=tray table=items row=current\n"
        "                when field=primary_opens_menu negate=#true\n"
        "            }\n"
        "        }\n"
        "        secondary-press popup=menu row=current { when field=has_menu { source "
        "provider=tray table=items row=current } }\n"
        "        middle-press provider=tray action=secondary close_popup=#true\n"
        "    }\n"
        "}\n"
        "view main type=repeat {\n"
        "    source provider=tray table=items\n"
        "    use item\n"
        "}\n"
        "output view=main\n";
    struct gb_declarations *d = nullptr;
    struct gb_schema_error error = {};
    CHECK(sc_compile(valid5, &d, &error) == 0);
    sc_invariants(d);
    const struct gb_decl_view *main_view = gb_declarations_view(d, 1);
    CHECK((main_view->pointer_actions & (GB_VIEW_POINTER_ACTIONS | GB_VIEW_POPUP_ACTIONS |
                                         GB_VIEW_ACTIVATION | GB_VIEW_SCREEN_HINTS)) ==
          (GB_VIEW_POINTER_ACTIONS | GB_VIEW_POPUP_ACTIONS | GB_VIEW_ACTIVATION |
           GB_VIEW_SCREEN_HINTS));
    gb_declarations_destroy(&d);

    const char *bad5[] = {
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=provider provider=p { actions primary-press:272=go }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=provider provider=p { actions secondary-press:any=go }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=provider provider=p { actions middle-press:274=go }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=provider provider=p { actions { (array)click } }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view pop type=text text=x\n"
        "view a type=text text=y { actions { primary-press popup=pop { on_close provider=p "
        "action=c { args { x @event=screen_x } } } } }\n"
        "output view=a\n",
        "schema 1\n"
        "view pop type=text text=x\n"
        "view a type=text text=y { actions { primary-press popup=pop { on_open popup=pop } } }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view pop type=text text=x\n"
        "view a type=text text=y { actions { primary-press popup=pop { on_close provider=p "
        "action=c close_popup=#true } } }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=text text=y {\n"
        "    actions {\n"
        "        click provider=p action=c {\n"
        "            source provider=p table=t row=0\n"
        "            when negate=#true\n"
        "        }\n"
        "    }\n"
        "}\n"
        "output view=a\n"};
    for (size_t i = 0; i < sizeof(bad5) / sizeof(*bad5); ++i) {
        int r = sc_compile(bad5[i], &d, &error);
        CHECK(r < 0 && !d && error.error == r && error.message[0]);
    }

    const char valid6[] =
        "schema 1\n"
        "provider mpd1 module=mpd.wasm { grants { s kind=stream { config "
        "socket=\"~/.config/mpd/socket\" connections=3 } } }\n"
        "provider mpd2 module=mpd.wasm { grants { s kind=stream { config "
        "host=\"/home/u/.config/mpd/socket\" port=6600 connections=3 } } }\n"
        "provider mpd3 module=mpd.wasm { grants { s kind=stream { config "
        "host=\"~/.config/mpd/socket\" } } }\n"
        "provider mpd4 module=mpd.wasm { grants { s kind=stream { config "
        "path=\"~/.config/mpd/socket\" } } }\n"
        "provider mpd5 module=mpd.wasm { grants { s kind=stream { config host=\"127.0.0.1\" "
        "port=6600 } } }\n"
        "provider tray module=tray.wasm\n"
        "view cal layout=column {\n"
        "    repeat {\n"
        "        source provider=tray table=days\n"
        "        column {\n"
        "            text T when=is_today\n"
        "            text R { when field=in_month negate=#false }\n"
        "            text O { when field=in_month negate=#true }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view menu layout=column {\n"
        "    text when=has_title {\n"
        "        source provider=tray table=menu row=0\n"
        "        parts { - column=title }\n"
        "    }\n"
        "    text empty { when field=has_items negate=#true { source provider=tray table=menu "
        "row=0 } }\n"
        "}\n"
        "view main layout=row {\n"
        "    text a { actions { primary-press popup=menu size=auto { ready_when field=ready "
        "negate=#true { source provider=tray table=menu row=0 } } } }\n"
        "    text b { actions { primary-press popup=cal { size 280 auto } } }\n"
        "    text c { actions { primary-press popup=cal { size auto 300 } } }\n"
        "    text d { actions { primary-press popup=cal } }\n"
        "}\n"
        "output view=main\n";
    CHECK(sc_compile(valid6, &d, &error) == 0);
    sc_invariants(d);
    for (uint32_t i = 0; i < 4; ++i) {
        const struct gb_decl_grant *g = gb_declarations_provider_grant(d, i, 0);
        const struct gb_decl_stream *st = gb_declarations_stream(d, i, 0);
        CHECK(g && st && g->kind == GB_GRANT_STREAM && g->location == GB_PATH_ABSOLUTE &&
              st->kind == GB_DECL_UNIX && st->port == 0);
    }
    const struct gb_decl_stream *tcp = gb_declarations_stream(d, 4, 0);
    CHECK(tcp && tcp->kind == GB_DECL_TCP && tcp->port == 6600);
    uint32_t when_nodes = 0, row_when_nodes = 0, neg_when_nodes = 0;
    for (uint32_t i = 0; i < gb_declarations_node_count(d); ++i) {
        struct gb_decl_node_when nw = {};
        int wr = gb_declarations_node_when(d, i, &nw);
        CHECK(wr == 0 || wr == 1);
        if (wr == 1) {
            ++when_nodes;
            if (nw.cell.flags & GB_BIND_CURRENT_ROW)
                ++row_when_nodes;
            if (nw.negate)
                ++neg_when_nodes;
        }
    }
    CHECK(when_nodes == 5 && row_when_nodes == 3 && neg_when_nodes == 2);
    uint32_t seen_auto_both = 0, seen_auto_h = 0, seen_auto_w = 0, seen_fixed = 0;
    for (uint32_t i = 0; i < gb_declarations_action_count(d); ++i) {
        const struct gb_decl_action *act = gb_declarations_action(d, i);
        if (!gb_action_is_popup(act))
            continue;
        struct gb_popup_policy pol = gb_action_popup_policy(act);
        uint32_t ab = pol.rules & (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT);
        if (ab == (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT)) {
            CHECK(pol.width == 480 && pol.height == 480 &&
                  act->popup_ready_when != GB_SCHEMA_NONE &&
                  (act->action_flags & GB_ACTION_READY_WHEN_NEGATE));
            ++seen_auto_both;
        } else if (ab == GB_POPUP_AUTO_HEIGHT) {
            CHECK(pol.width == 280 && pol.height == 480);
            ++seen_auto_h;
        } else if (ab == GB_POPUP_AUTO_WIDTH) {
            CHECK(pol.width == 480 && pol.height == 300);
            ++seen_auto_w;
        } else {
            CHECK(pol.width == 480 && pol.height == 320 && act->popup_ready_when == GB_SCHEMA_NONE);
            ++seen_fixed;
        }
    }
    CHECK(seen_auto_both == 1 && seen_auto_h == 1 && seen_auto_w == 1 && seen_fixed == 1);
    gb_declarations_destroy(&d);

    CHECK(sc_compile("schema 1\n"
                     "provider p module=p.wasm\n"
                     "view sub type=text text=x { when field=ok { source provider=p table=t "
                     "row=current } }\n"
                     "view main use=sub\n"
                     "output view=main\n",
                     &d, &error) == -EINVAL &&
          !d && strstr(error.message, "repeat-row"));

    const char *bad6[] = {
        "schema 1\n"
        "view a type=text text=x when=ok\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm\n"
        "view a type=text when=\"\" {\n"
        "    source provider=p table=t row=0\n"
        "    parts { - column=x }\n"
        "}\n"
        "output view=a\n",
        "schema 1\n"
        "view pop type=text text=x\n"
        "view a type=text text=y { actions { primary-press popup=pop size=fit } }\n"
        "output view=a\n",
        "schema 1\n"
        "view pop type=text text=x\n"
        "view a type=text text=y { actions { primary-press popup=pop { size 200 fit } } }\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm { grants { s kind=stream { config path=\"/a\" socket=\"/b\" } } "
        "}\n"
        "view a type=text text=x\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm { grants { s kind=stream { config socket=\"/a/sock\" port=6600 } "
        "} }\n"
        "view a type=text text=x\n"
        "output view=a\n",
        "schema 1\n"
        "provider p module=p.wasm { grants { s kind=stream { config host=\"/a/sock\" port=70000 } "
        "} }\n"
        "view a type=text text=x\n"
        "output view=a\n"};
    for (size_t i = 0; i < sizeof(bad6) / sizeof(*bad6); ++i) {
        int r = sc_compile(bad6[i], &d, &error);
        CHECK(r < 0 && !d && error.error == r && error.message[0]);
    }
    gb_config_image_free(&sc_input);
}

static void test_schema(void)
{
    struct gb_declarations *buckets;
    struct gb_schema_error error;
    CHECK(sc_compile("schema 1\n"
                     "provider a module=a scope=seat start=on-demand\n"
                     "provider b module=b scope=global\n"
                     "provider c module=c scope=output\n"
                     "provider d module=d scope=seat\n"
                     "provider e module=e start=on-demand\n"
                     "provider f module=f scope=output start=on-demand\n"
                     "view main type=text text=\"\"\n"
                     "output view=main\n",
                     &buckets, &error) == 0);
    sc_invariants(buckets);
    gb_declarations_destroy(&buckets);
    gb_config_image_free(&sc_input);
    sc_cascade();
    sc_glass();
    sc_invalid();
    sc_deep_and_rows();
    sc_popups_when_and_streams();
}

static void test_schema_faults(void)
{
    char *source = nullptr;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    fputs("schema 1\n"
          "theme font_size=13\n"
          "provider p module=p.wasm\n"
          "provider q module=q.wasm\n"
          "view main layout=row {\n"
          "actions {\n",
          f);
    for (unsigned i = 0; i < 40; ++i)
        fprintf(f,
                "%s\"click:%u\" provider=p action=test { source provider=q table=other row=%u; "
                "args { nested { - { value @cell=c%u; x @event=x; literal { @literal "
                "@cell=\"ordinary data\" } } } } }\n",
                i ? "" : "", i + 100, i, i);
    fputs("}\n", f);
    for (unsigned i = 0; i < 100; ++i)
        fputs("column {", f);
    fputs("text { source provider=p table=t row=\"18446744073709551615\"; parts {\n"
          "- text=prefix\n",
          f);
    for (unsigned i = 0; i < 200; ++i) {
        fprintf(f, "- column=c%u format=percent", i % 40);
        if (i % 2)
            fputs(" fallback=\"?\"", f);
        if (i % 3 == 0)
            fprintf(f, " { source provider=q table=other row=%u }", i % 7);
        fputs("\n"
              "- text=\"_\"\n",
              f);
        if (i % 20 == 0)
            fputs("- stale=\" stale\" { source provider=p table=t row=current }\n", f);
    }
    fputs("}}", f);
    for (unsigned i = 0; i < 100; ++i)
        fputs("}", f);
    fputs("}\n"
          "output view=main height=30\n",
          f);
    for (unsigned i = 0; i < 200; ++i)
        fprintf(f,
                "output {\n"
                "    match name=\"DP-[0-9]*[a-zα-ω]*?%s\"\n"
                "    style opacity=0.5\n"
                "}\n",
                i ? "" : "x");
    CHECK(fclose(f) == 0 && length <= UINT32_MAX);

    struct gb_schema_error syntax;
    struct gb_config_image image = {};
    struct gb_config config;
    CHECK(gb_kdl_config((struct gb_bytes){(const uint8_t *)source, (uint32_t)length}, 1 << 26,
                        &image, &syntax) == 0 &&
          gb_config_open(&config, (struct gb_bytes){image.data, image.length}, nullptr) == 0);
    free(source);

    cs_hook_calloc = true;
    cs_max_live = 64;
    cs_calls = cs_live = cs_retained = cs_peak = 0;
    cs_fail_at = SIZE_MAX;
    struct gb_declarations *d;
    struct gb_schema_error error;
    CHECK(gb_declarations_compile(&d, &config, 1 << 26, &error) == 0 &&
          cs_retained == gb_declarations_allocation(d));
    size_t total = cs_calls, needed = cs_peak;
    gb_declarations_destroy(&d);
    CHECK(!cs_live && !cs_retained && total > 20);
    for (size_t i = 0; i < total; ++i) {
        cs_calls = 0;
        cs_peak = 0;
        cs_fail_at = i;
        CHECK(gb_declarations_compile(&d, &config, 1 << 26, &error) == -ENOMEM && !d &&
              error.error == -ENOMEM && !cs_live && !cs_retained);
    }
    cs_fail_at = SIZE_MAX;
    CHECK(gb_declarations_compile(&d, &config, needed - 1, &error) == -ENOSPC && !d && !cs_live);
    CHECK(gb_declarations_compile(&d, &config, needed, &error) == 0);
    struct gb_output_identity identity = {.name = GB_BYTES_LITERAL("unmatched")};
    struct gb_glob_workspace *workspace = nullptr;
    struct gb_output_effective old = {};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &identity, &workspace, 1 << 20,
                                  &old) == 0 &&
          old.height == 30);
    gb_glob_workspace_destroy(&workspace);
    size_t baseline = cs_retained;
    struct gb_style_declaration *previous = old.styles;
    identity.name = GB_BYTES_LITERAL("DP-1alpha-z");
    cs_calls = 0;
    struct gb_output_effective fresh = {};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &identity, &workspace, 1 << 20,
                                  &fresh) == 0 &&
          fresh.style_count == 200);
    size_t resolution_calls = cs_calls;
    gb_output_effective_destroy(&fresh);
    gb_glob_workspace_destroy(&workspace);
    CHECK(cs_retained == baseline);
    for (size_t i = 0; i < resolution_calls; ++i) {
        cs_calls = 0;
        cs_fail_at = i;
        CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &identity, &workspace, 1 << 20,
                                      &old) == -ENOMEM &&
              old.styles == previous && old.style_count == 1 && old.height == 30);
        gb_glob_workspace_destroy(&workspace);
        CHECK(cs_retained == baseline);
    }
    cs_fail_at = SIZE_MAX;
    gb_output_effective_destroy(&old);
    gb_declarations_destroy(&d);
    CHECK(!cs_live && !cs_retained);

    cs_hook_calloc = false;
    gb_config_image_free(&image);
    cs_hook_calloc = true;

    char pattern[1024] = {};
    for (unsigned i = 0; i < 100; ++i)
        memcpy(pattern + i * 7, "[a-z]?*", 7);
    struct gb_bytes long_pattern = {(const uint8_t *)pattern, 700};
    struct gb_globs *globs = nullptr;
    uint32_t id;
    CHECK(gb_globs_add(&globs, GB_BYTES_LITERAL("abc"), 1 << 20, &id, nullptr) == 0);
    cs_calls = 0;
    CHECK(gb_globs_add(&globs, long_pattern, 1 << 20, &id, nullptr) == 0);
    size_t glob_calls = cs_calls;
    gb_globs_destroy(&globs);
    for (size_t i = 0; i < glob_calls; ++i) {
        CHECK(gb_globs_add(&globs, GB_BYTES_LITERAL("abc"), 1 << 20, &id, nullptr) == 0);
        cs_calls = 0;
        cs_fail_at = i;
        id = 999;
        CHECK(gb_globs_add(&globs, long_pattern, 1 << 20, &id, nullptr) == -ENOMEM && id == 999 &&
              gb_globs_count(globs) == 1);
        struct gb_glob_text text;
        bool matches = false;
        CHECK(gb_glob_text_prepare(&text, GB_BYTES_LITERAL("abc"), nullptr) == 0 &&
              gb_globs_match(globs, 0, &text, &workspace, 1 << 20, &matches) == 0 && matches);
        cs_fail_at = SIZE_MAX;
        CHECK(gb_globs_add(&globs, long_pattern, 1 << 20, &id, nullptr) == 0 && id == 1);
        gb_globs_destroy(&globs);
        gb_glob_workspace_destroy(&workspace);
        CHECK(!cs_live && !cs_retained);
    }
    cs_hook_calloc = false;
    cs_max_live = 512;
}

static void test_provider_and_stream_plans(void)
{
    const struct gb_bytes source = GB_BYTES_LITERAL(
        "schema 1\n"
        "provider p module=\"bundle:modules/p.wasm\" {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    config private=secret\n"
        "    limits stack_bytes=\"64KiB\" memory_pages=17 input_bytes=\"8KiB\" "
        "output_bytes=\"2MiB\" model_bytes=\"16MiB\" pending_events=12 call_timeout=\"2.5s\"\n"
        "    grants {\n"
        "        stats kind=snapshot { config path=\"/proc/stat\" max_bytes=\"4KiB\" }\n"
        "        tick kind=timer { config minimum_period=\"0.25ms\" }\n"
        "    }\n"
        "}\n"
        "provider q module=\"./q.wasm\"\n"
        "provider r module=\"/r.wasm\" { limits cpu_share=0.25 slice_target=\"500us\" }\n"
        "provider s module=s.wasm { (array)imports bar.calendar }\n"
        "provider t module=t.wasm {\n"
        "    imports bar.calendar bar.monotonic_ns bar.entropy\n"
        "    limits address_space_bytes=\"1GiB\" icu_heap_bytes=\"8MiB\" calendar_work=7\n"
        "}\n"
        "provider u module=frame.wasm {\n"
        "    limits input_bytes=\"8KiB\"\n"
        "    grants { frames kind=frame { config allocation_bytes=\"128KiB\" max_bytes=\"4KiB\" } "
        "}\n"
        "}\n"
        "provider v module=v.wasm { limits address_space_bytes=\"1GiB\" }\n"
        "view main type=text text=ok\n"
        "output view=main\n");
    struct gb_schema_error error;
    int fd;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 24, &error) == 0);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 24) == 0 && close(fd) == 0);
    const struct gb_decl_provider_plan *p = gb_declarations_provider_plan(d, 0);
    CHECK(p && p->limits.stack_bytes == 65536 && p->limits.memory_pages == 17 &&
          p->limits.input_bytes == 8192 && p->limits.output_bytes == 2 * 1024 * 1024 &&
          p->limits.model_bytes == 16 * 1024 * 1024 && p->limits.pending_events == 12 &&
          p->limits.call_timeout_ns == 2'500'000'000 &&
          p->limits.capabilities == GB_WASM_CAP_MONOTONIC && p->service_bytes == 4096 &&
          p->file_count == 2 && p->grant_count == 2);
    CHECK(gb_declarations_provider(d, 0)->module_location == GB_PATH_BUNDLE &&
          !strcmp(gb_declarations_module_path(d, 0), "modules/p.wasm") &&
          gb_declarations_provider(d, 1)->module_location == GB_PATH_CONFIG &&
          gb_declarations_provider(d, 2)->module_location == GB_PATH_ABSOLUTE);
    const struct gb_decl_grant *g = gb_declarations_provider_grant(d, 0, 0);
    CHECK(g->kind == GB_GRANT_SNAPSHOT && g->location == GB_PATH_ABSOLUTE &&
          g->file.max_bytes == 4096 && !strcmp(gb_declarations_file_path(d, 0, 0), "/proc/stat"));
    g = gb_declarations_provider_grant(d, 0, 1);
    CHECK(g->kind == GB_GRANT_TIMER && g->timer.minimum_ns == 250000);
    struct gb_bytes bytes = gb_declarations_provider_configuration(d, 0);
    struct gb_config config;
    uint32_t field;
    CHECK(gb_config_open(&config, bytes, nullptr) == 0 &&
          gb_config_find(&config, 0, GB_BYTES_LITERAL("private"), &field) == 0 &&
          gb_config_find(&config, 0, GB_BYTES_LITERAL("grants"), &field) == -ENOENT &&
          gb_config_find(&config, 0, GB_BYTES_LITERAL("imports"), &field) == -ENOENT);
    CHECK(p->initial_bytes == 76 + bytes.length + 48 + 5 + 48 + 4);
    p = gb_declarations_provider_plan(d, 3);
    CHECK(p->limits.capabilities == GB_WASM_CAP_CALENDAR &&
          p->limits.address_bytes == (UINT64_C(512) << 20) && p->limits.icu_bytes == (16 << 20) &&
          p->limits.calendar_work == 64);
    p = gb_declarations_provider_plan(d, 4);
    CHECK(p->limits.capabilities == GB_WASM_CAP_ALL &&
          p->limits.address_bytes == (UINT64_C(1) << 30) && p->limits.icu_bytes == (8 << 20) &&
          p->limits.calendar_work == 7);
    bytes = gb_declarations_provider_configuration(d, 1);
    const struct gb_decl_provider_plan *frame = gb_declarations_provider_plan(d, 5);
    g = gb_declarations_provider_grant(d, 5, 0);
    CHECK(frame->grant_count == 1 && frame->service_bytes == (128 << 10) &&
          frame->limits.input_bytes == 8192 && g->kind == GB_GRANT_FRAME &&
          g->frame.allocation_bytes == (128 << 10) && g->frame.result_bytes == 4096);
    struct gb_config_value root;
    CHECK(gb_config_open(&config, bytes, nullptr) == 0 && gb_config_get(&config, 0, &root) == 0 &&
          root.kind == GB_CONFIG_TABLE && !root.children.count &&
          !gb_declarations_provider_plan(d, 1)->limits.capabilities &&
          gb_declarations_provider_plan(d, 2)->limits.cpu_share == 0.25 &&
          gb_declarations_provider_plan(d, 2)->limits.slice_target_ns == 500000);
    const struct gb_decl_provider_plan *as_plan = gb_declarations_provider_plan(d, 6);
    CHECK(as_plan && !as_plan->limits.capabilities &&
          as_plan->limits.address_bytes == (UINT64_C(1) << 30) && !as_plan->limits.icu_bytes &&
          !as_plan->limits.calendar_work);
    gb_declarations_destroy(&d);

    const char *invalid_plans[] = {
        "module=bundle:",
        "module=\"bundle:/p.wasm\"",
        "module=p { limits unknown=1 }",
        "module=p { limits memory_pages=65537 }",
        "module=p { limits input_bytes=\"10B\" }",
        "module=p { (array)imports wasi_snapshot_preview1.fd_read }",
        "module=p { limits address_space_bytes=\"1MiB\" }",
        "module=p { limits address_space_bytes=\"18446744073709551615B\" }",
        "module=p { limits icu_heap_bytes=\"1MiB\" }",
        "module=p { limits calendar_work=1 }",
        "module=p {\n"
        "    (array)imports bar.calendar\n"
        "    limits calendar_work=0\n"
        "}",
        "module=p {\n"
        "    (array)imports bar.calendar\n"
        "    limits icu_heap_bytes=\"2GiB\" address_space_bytes=\"1GiB\"\n"
        "}",
        "module=p {\n"
        "    (array)imports bar.calendar\n"
        "    limits output_bytes=\"111B\"\n"
        "}",
        "module=p {\n"
        "    (array)imports bar.calendar\n"
        "    limits address_space_bytes=\"18446744073709551615B\"\n"
        "}",
        "module=p { grants { x kind=snapshot { config path=x max_bytes=\"0B\" } } }",
        "module=p { grants { x kind=snapshot { config path=x writable=#true } } }",
        "module=p { grants { x kind=block { config path=x writable=yes } } }",
        "module=p { grants { x kind=block { config chunk_bytes=512 } } }",
        "module=p { grants { x kind=block { config path=x chunk_bytes=0 } } }",
        "module=p {\n"
        "    limits input_bytes=\"4KiB\"\n"
        "    grants { x kind=block { config path=x chunk_bytes=\"4KiB\" } }\n"
        "}",
        "module=p { grants { x kind=frame { config max_bytes=\"55B\" } } }",
        "module=p { grants { x kind=frame { config allocation_bytes=\"0B\" } } }",
        "module=p { grants { x kind=frame { config rate=60 } } }",
        "module=p {\n"
        "    limits input_bytes=\"4KiB\"\n"
        "    grants { x kind=frame { config max_bytes=\"4KiB\" } }\n"
        "}",
        "module=p {\n"
        "    limits input_bytes=\"4KiB\"\n"
        "    grants { x kind=snapshot { config path=x max_bytes=\"4KiB\" } }\n"
        "}"};
    for (size_t i = 0; i < sizeof(invalid_plans) / sizeof(*invalid_plans); ++i) {
        char input[1024];
        snprintf(input, sizeof(input),
                 "schema 1\n"
                 "provider p %s\n"
                 "view main type=text text=\"\"\n"
                 "output view=main\n",
                 invalid_plans[i]);
        CHECK(gb_declarations_prepare_file(
                  &fd, (struct gb_bytes){(const uint8_t *)input, (uint32_t)strlen(input)}, 1 << 20,
                  &error) < 0 &&
              fd == -1 && error.error && error.message[0]);
    }

    const struct gb_bytes stream_src =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=p.wasm {\n"
                         "    grants {\n"
                         "        a kind=stream { config path=\"bundle:sockets/music\" }\n"
                         "        b kind=stream { config path=\"../music\" connections=2 }\n"
                         "        c kind=stream { config host=\"bücher.example\" port=6600 "
                         "connections=3 receive_bytes=\"2MiB\" send_bytes=\"64KiB\" "
                         "allocation_bytes=\"8MiB\" resolution_bytes=\"1MiB\" "
                         "address_bytes=\"8KiB\" connect_timeout=\"2.5s\" attempt_delay=\"100ms\" "
                         "tcp_nodelay=#false socket_receive_bytes=0 socket_send_bytes=\"16KiB\" }\n"
                         "        z kind=snapshot { config path=\"/proc/stat\" max_bytes=16 }\n"
                         "    }\n"
                         "}\n"
                         "view main type=text text=value\n"
                         "output view=main\n");
    CHECK(!gb_declarations_prepare_file(&fd, stream_src, 1 << 24, &error) &&
          !gb_declarations_map_trusted(&d, fd, 1 << 24) && !close(fd));
    p = gb_declarations_provider_plan(d, 0);
    CHECK(p && p->grant_count == 4 && p->file_count == 2 && p->service_bytes == (19u << 20) + 16 &&
          p->limits.input_bytes == (2u << 20) + 108);
    const struct gb_decl_stream *sa = gb_declarations_stream(d, 0, 0),
                                *sb = gb_declarations_stream(d, 0, 1),
                                *sc = gb_declarations_stream(d, 0, 2);
    CHECK(sa && sb && sc && !gb_declarations_stream(d, 0, 3) && !gb_declarations_stream(d, 0, 4));
    CHECK(sa->kind == GB_DECL_UNIX && !sa->port && !sa->resolution_bytes && !sa->no_delay &&
          !strcmp(gb_declarations_stream_name(d, 0, 0), "sockets/music") &&
          gb_declarations_provider_grant(d, 0, 0)->location == GB_PATH_BUNDLE);
    CHECK(sb->kind == GB_DECL_UNIX && sb->connections == 2 &&
          gb_declarations_provider_grant(d, 0, 1)->location == GB_PATH_CONFIG &&
          !strcmp(gb_declarations_stream_name(d, 0, 1), "../music"));
    CHECK(sc->kind == GB_DECL_TCP && sc->port == 6600 && sc->connections == 3 &&
          sc->connect_timeout_ns == 2'500'000'000 && sc->attempt_delay_ns == 100'000'000 &&
          sc->receive_bytes == 2u << 20 && sc->send_bytes == 64u << 10 &&
          sc->address_bytes == 8192 && sc->socket_receive_bytes == 0 &&
          sc->socket_send_bytes == 16384 && !sc->no_delay &&
          !strcmp(gb_declarations_stream_name(d, 0, 2), "bücher.example"));
    gb_declarations_destroy(&d);

    const struct gb_bytes v6_src = GB_BYTES_LITERAL(
        "schema 1\n"
        "provider p module=p.wasm { grants { a kind=stream { config host=\"::1%lo\" port=1 } } }\n"
        "view main type=text text=value\n"
        "output view=main\n");
    CHECK(!gb_declarations_prepare_file(&fd, v6_src, 1 << 24, &error) &&
          !gb_declarations_map_trusted(&d, fd, 1 << 24) && !close(fd));
    sa = gb_declarations_stream(d, 0, 0);
    CHECK(sa && sa->kind == GB_DECL_TCP && sa->port == 1 && sa->no_delay && sa->connections == 4 &&
          sa->attempt_delay_ns == 250'000'000 && sa->address_bytes == 4096 &&
          !strcmp(gb_declarations_stream_name(d, 0, 0), "::1%lo"));
    gb_declarations_destroy(&d);

    const struct gb_bytes auto_src =
        GB_BYTES_LITERAL("schema 1\n"
                         "provider p module=p.wasm {\n"
                         "    grants {\n"
                         "        a kind=stream { config }\n"
                         "        b kind=stream { config path=auto }\n"
                         "        c kind=stream { config host=auto port=6601 }\n"
                         "    }\n"
                         "}\n"
                         "view main type=text text=value\n"
                         "output view=main\n");
    CHECK(!gb_declarations_prepare_file(&fd, auto_src, 1 << 24, &error) &&
          !gb_declarations_map_trusted(&d, fd, 1 << 24) && !close(fd));
    sa = gb_declarations_stream(d, 0, 0);
    sb = gb_declarations_stream(d, 0, 1);
    sc = gb_declarations_stream(d, 0, 2);
    CHECK(sa && sa->kind == GB_DECL_STREAM_AUTO && !sa->port && sa->no_delay &&
          sa->connections == 4 && sa->attempt_delay_ns == 250'000'000 &&
          sa->resolution_bytes == (256u << 10) && sa->address_bytes == 4096 &&
          !strcmp(gb_declarations_stream_name(d, 0, 0), ""));
    CHECK(sb && sb->kind == GB_DECL_STREAM_AUTO && !sb->port &&
          !strcmp(gb_declarations_stream_name(d, 0, 1), ""));
    CHECK(sc && sc->kind == GB_DECL_STREAM_AUTO && sc->port == 6601 &&
          !strcmp(gb_declarations_stream_name(d, 0, 2), ""));
    gb_declarations_destroy(&d);

    const char *invalid_streams[] = {
        "path=auto port=6600",
        "port=0",
        "host=\"\"",
        "path=a host=b port=1",
        "host=a",
        "host=a port=0",
        "host=a port=65536",
        "host=a port=-1",
        "path=a port=1",
        "path=a tcp_nodelay=#false",
        "path=\"bundle:/a\"",
        "path=a connections=0",
        "path=a receive_bytes=0",
        "path=a allocation_bytes=0",
        "host=a port=1 attempt_delay=\"9ms\"",
        "host=a port=1 address_bytes=43",
        "host=a port=1 resolution_bytes=0",
        "path=a socket_send_bytes=2147483648",
        "path=a socket_receive_bytes=-1",
        "endpoint=\"unix:/a\"",
        "path=\"\"",
        "path=a connect_timeout=0",
        "host=a port=1 connections=2 resolution_bytes=\"18446744073709551615B\""};
    for (unsigned i = 0; i < sizeof(invalid_streams) / sizeof(*invalid_streams); ++i) {
        char text[4096];
        int n = snprintf(text, sizeof(text),
                         "schema 1\n"
                         "provider p module=p { grants { a kind=stream { config %s } } }\n"
                         "view main type=text text=x\n"
                         "output view=main\n",
                         invalid_streams[i]);
        CHECK(n > 0 && (size_t)n < sizeof(text));
        CHECK(gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)text, (uint32_t)n},
                                           1 << 24, &error) < 0 &&
              fd == -1 && error.error && error.message[0] && error.start <= error.end &&
              error.end <= (uint32_t)n);
    }
    const char *const overflow =
        "schema 1\n"
        "provider p module=p {\n"
        "    grants {\n"
        "        a kind=stream { config path=a allocation_bytes=\"18446744073709551615B\" }\n"
        "        z kind=snapshot { config path=b max_bytes=1 }\n"
        "    }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main\n";
    CHECK(gb_declarations_prepare_file(
              &fd, (struct gb_bytes){(uint8_t *)overflow, (uint32_t)strlen(overflow)}, 1 << 24,
              &error) == -EOVERFLOW);
}

static void ac_invariants(const struct gb_declarations *d)
{
    const struct gb_config *input = gb_declarations_input(d);
    for (uint32_t node = 0; node < gb_declarations_node_count(d); ++node) {
        const struct gb_decl_node *n = gb_declarations_node(d, node);
        if (n->actions == GB_SCHEMA_NONE)
            continue;
        const struct gb_decl_action_group *g = gb_declarations_action_group(d, n->actions);
        CHECK(g && g->count);
        for (uint32_t action = g->first; action < g->first + g->count; ++action) {
            const struct gb_decl_action *a = gb_declarations_action(d, action);
            struct gb_decl_action_program p;
            CHECK(a && a->provider < gb_declarations_provider_count(d) &&
                  gb_declarations_action_program(d, action, &p) == 0 && p.count);
            if (action > g->first) {
                const struct gb_decl_action *previous = gb_declarations_action(d, action - 1);
                CHECK(previous->trigger < a->trigger ||
                      (previous->trigger == a->trigger && previous->code < a->code));
            }
            uint64_t keys = 0, texts = 0;
            uint32_t children = 1, dynamic = 0, events = 0;
            bool row = false;
            for (uint32_t i = 0; i < p.bindings.cell_count; ++i) {
                const struct gb_binding_code_cell *c = &p.bindings.cells[i];
                CHECK(c->source < p.bindings.source_count && !(c->flags & ~GB_BIND_CURRENT_ROW) &&
                      c->column <= p.bindings.strings.length &&
                      c->column_length <= p.bindings.strings.length - c->column);
                row |= (c->flags & GB_BIND_CURRENT_ROW) != 0;
            }
            CHECK(row == p.bindings.requires_row);
            for (uint32_t i = 0; i < p.count; ++i) {
                const struct gb_argument_node *arg = &p.nodes[i];
                struct gb_config_value origin;
                CHECK(gb_config_get(input, gb_argument_source(arg), &origin) == 0);
                keys += i ? origin.key.length : 0;
                switch (gb_argument_kind(arg)) {
                case GB_ARGUMENT_LITERAL: {
                    struct gb_config_value v;
                    CHECK(!arg->b && gb_config_get(input, arg->a, &v) == 0 &&
                          v.kind < GB_CONFIG_TABLE);
                    if (v.kind == GB_CONFIG_STRING ||
                        (v.kind >= GB_CONFIG_DATE && v.kind <= GB_CONFIG_OFFSET_DATETIME))
                        texts += v.text.length;
                    break;
                }
                case GB_ARGUMENT_CELL:
                    CHECK(arg->a < p.bindings.cell_count);
                    ++dynamic;
                    break;
                case GB_ARGUMENT_EVENT:
                    CHECK(arg->a < GB_EVENT_FIELDS);
                    events |= 1u << arg->a;
                    ++dynamic;
                    break;
                case GB_ARGUMENT_TABLE:
                case GB_ARGUMENT_ARRAY:
                    CHECK(arg->a == children && arg->a > i && arg->b <= p.count - children);
                    children += arg->b;
                    break;
                default:
                    CHECK(false);
                }
            }
            CHECK(children == p.count && keys == p.key_bytes && texts == p.text_bytes &&
                  events == p.events);
            uint32_t links = 0;
            for (uint32_t i = p.dynamic; i != GB_SCHEMA_NONE; i = p.nodes[i].b) {
                CHECK(i < p.count && (gb_argument_kind(&p.nodes[i]) == GB_ARGUMENT_CELL ||
                                      gb_argument_kind(&p.nodes[i]) == GB_ARGUMENT_EVENT));
                CHECK(p.nodes[i].b == GB_SCHEMA_NONE || p.nodes[i].b > i);
                ++links;
            }
            CHECK(links == dynamic);
        }
    }
}

static struct gb_declarations *ac_compile(const char *text)
{
    uint32_t length = (uint32_t)strlen(text);
    struct gb_schema_error syntax;
    struct gb_config_image bytes = {};
    CHECK(gb_kdl_config((struct gb_bytes){(const uint8_t *)text, length}, 1 << 26, &bytes,
                        &syntax) == 0);
    struct gb_config input;
    CHECK(gb_config_open(&input, (struct gb_bytes){bytes.data, bytes.length}, nullptr) == 0);
    struct gb_declarations *heap = nullptr;
    struct gb_schema_error error;
    CHECK(gb_declarations_compile(&heap, &input, 1 << 26, &error) == 0);
    ac_invariants(heap);
    int fd = -1;
    CHECK(gb_declarations_prepare_file(&fd, (struct gb_bytes){(const uint8_t *)text, length},
                                       1 << 26, &error) == 0);
    struct gb_declarations *mapped = nullptr;
    CHECK(gb_declarations_map_trusted(&mapped, fd, 1 << 26) == 0 && close(fd) == 0);
    ac_invariants(mapped);
    for (uint32_t i = 0; i < gb_declarations_node_count(heap); ++i) {
        const struct gb_decl_node *a = gb_declarations_node(heap, i),
                                  *b = gb_declarations_node(mapped, i);
        CHECK(a->actions == b->actions);
        if (a->actions == GB_SCHEMA_NONE)
            continue;
        const struct gb_decl_action_group *g = gb_declarations_action_group(heap, a->actions),
                                          *h = gb_declarations_action_group(mapped, b->actions);
        CHECK(!memcmp(g, h, sizeof(*g)));
        for (uint32_t j = 0; j < g->count; ++j) {
            uint32_t id = g->first + j;
            CHECK(!memcmp(gb_declarations_action(heap, id), gb_declarations_action(mapped, id),
                          sizeof(struct gb_decl_action)));
            struct gb_decl_action_program x, y;
            CHECK(gb_declarations_action_program(heap, id, &x) == 0 &&
                  gb_declarations_action_program(mapped, id, &y) == 0 && x.count == y.count &&
                  !memcmp(x.nodes, y.nodes, (size_t)x.count * sizeof(*x.nodes)));
        }
    }
    gb_declarations_destroy(&heap);
    gb_config_image_free(&bytes);
    return mapped;
}

static void ac_invalid(const char *actions, int expected)
{
    char source[4096];
    int n = snprintf(source, sizeof(source),
                     "schema 1\n"
                     "provider p module=\"bundle:mpd.wasm\"\n"
                     "view main type=text text=x { actions %s }\n"
                     "output view=main\n",
                     actions);
    CHECK(n > 0 && (size_t)n < sizeof(source));
    int fd = -1;
    struct gb_schema_error error;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)n}, 1 << 26, &error);
    CHECK(r == expected && fd == -1 && error.error == expected && error.end > error.start);
}

static void test_action_configuration(void)
{
    struct gb_declarations *buttons =
        ac_compile("schema 1\n"
                   "provider p module=bundle:p.wasm\n"
                   "view main type=text text=item {\n"
                   "    actions {\n"
                   "        click provider=p action=a { args { t @event=activation_token } }\n"
                   "        middle-click provider=p action=b activation_timeout=\"351ms\" { args { "
                   "t @event=activation_token } }\n"
                   "        secondary-click provider=p action=c activation_timeout=0 {\n"
                   "            args {\n"
                   "                t @event=activation_token\n"
                   "                x @event=screen_x\n"
                   "            }\n"
                   "        }\n"
                   "    }\n"
                   "}\n"
                   "output view=main\n");
    CHECK(gb_declarations_view(buttons, 0)->pointer_actions ==
          (GB_VIEW_POINTER_ACTIONS | GB_VIEW_ACTIVATION | GB_VIEW_SCREEN_HINTS));
    for (uint32_t id = 0; id < 3; ++id) {
        struct gb_decl_action_program p;
        const struct gb_decl_action *a = gb_declarations_action(buttons, id);
        CHECK(a && !gb_declarations_action_program(buttons, id, &p) &&
              p.activation_timeout_ns == (a->code == 272   ? 2000000000u
                                          : a->code == 274 ? 351000000u
                                                           : 0u));
    }
    gb_declarations_destroy(&buttons);
    struct gb_declarations *d =
        ac_compile("schema 1\n"
                   "provider p module=bundle:mpd.wasm\n"
                   "view main layout=row {\n"
                   "    text play {\n"
                   "        actions {\n"
                   "            click provider=p action=playid {\n"
                   "                source provider=p table=player row=0\n"
                   "                args {\n"
                   "                    id @cell=song_id\n"
                   "                    again @cell=song_id\n"
                   "                    x @event=x\n"
                   "                    literal { @literal @cell=untouched }\n"
                   "                    nested #true -7 1.25 (date)\"1979-05-27\"\n"
                   "                }\n"
                   "            }\n"
                   "        }\n"
                   "    }\n"
                   "    provider p { actions click=pause }\n"
                   "    text empty { actions }\n"
                   "    text buttons {\n"
                   "        actions {\n"
                   "            press:65535 provider=p action=a\n"
                   "            press:any provider=p action=b\n"
                   "            axis:1 provider=p action=c\n"
                   "        }\n"
                   "    }\n"
                   "}\n"
                   "output view=main\n");
    const struct gb_decl_node *node = gb_declarations_node(d, 1);
    const struct gb_decl_action_group *group = gb_declarations_action_group(d, node->actions);
    struct gb_decl_action_program p;
    CHECK(group && group->count == 1 && gb_declarations_action_program(d, group->first, &p) == 0 &&
          p.bindings.cell_count == 1 && p.bindings.source_count == 1 && !p.bindings.requires_row &&
          p.events == (1u << GB_EVENT_X));
    CHECK(gb_declarations_node(d, 3)->actions == GB_SCHEMA_NONE);
    gb_declarations_destroy(&d);
    d = ac_compile("schema 1\n"
                   "provider p module=bundle:mpd.wasm\n"
                   "view main type=repeat {\n"
                   "    source provider=p table=queue\n"
                   "    row {\n"
                   "        actions {\n"
                   "            click provider=p action=playid {\n"
                   "                source provider=p table=queue row=current\n"
                   "                args { id @cell=song_id }\n"
                   "            }\n"
                   "        }\n"
                   "        (array)children\n"
                   "    }\n"
                   "}\n"
                   "output view=main\n");
    CHECK(!gb_declarations_view(d, 0)->requires_row);
    node = gb_declarations_node(d, 1);
    group = gb_declarations_action_group(d, node->actions);
    CHECK(group && gb_declarations_action_program(d, group->first, &p) == 0 &&
          p.bindings.requires_row);
    gb_declarations_destroy(&d);
    ac_invalid("click=pause", -EINVAL);
    ac_invalid("{ click provider=missing action=pause }", -ENOENT);
    ac_invalid("{ mystery provider=p action=pause }", -EINVAL);
    ac_invalid("{ press:65536 provider=p action=pause }", -ERANGE);
    ac_invalid("{ axis:2 provider=p action=pause }", -ERANGE);
    ac_invalid("{\n"
               "    click provider=p action=pause\n"
               "    click:272 provider=p action=pause\n"
               "}",
               -EEXIST);
    ac_invalid("{ click provider=p action=pause { args { x @event=unknown } } }", -EINVAL);
    ac_invalid("{ motion provider=p action=x { args { t @event=activation_token } } }", -EINVAL);
    ac_invalid("{ wheel provider=p action=x { args { t @event=screen_x } } }", -EINVAL);
    ac_invalid("{ click provider=p action=x activation_timeout=\"2s\" }", -EINVAL);
    ac_invalid("{ click provider=p action=x activation_timeout=no { args { t "
               "@event=activation_token } } }",
               -EINVAL);
    ac_invalid("{ click provider=p action=pause { args { x @cell=song_id } } }", -EINVAL);
}

/* ---- 4. GBC1 wire codec, export faults & subtree projection -------------- */

static void cfg_text_is(struct gb_bytes text, const char *expected)
{
    CHECK(text.length == strlen(expected) && !memcmp(text.data, expected, text.length));
}

static void cfg_invariants(const struct gb_config *c)
{
    bool *seen = calloc(c->count, sizeof(*seen));
    CHECK(seen);
    seen[0] = true;
    uint32_t members = 0;
    for (uint32_t i = 0; i < c->count; ++i) {
        struct gb_config_value v;
        CHECK(gb_config_get(c, i, &v) == 0 && v.start <= v.end && v.end <= c->origin_limit);
        if (!i)
            CHECK(!v.key.length);
        if (v.kind != GB_CONFIG_TABLE && v.kind != GB_CONFIG_ARRAY)
            continue;
        struct gb_bytes previous = {};
        for (uint32_t j = 0; j < v.children.count; ++j) {
            uint32_t id;
            CHECK(gb_config_child(c, i, j, &id) == 0 && id > i && id < c->count && !seen[id]);
            seen[id] = true;
            ++members;
            struct gb_config_value child;
            CHECK(gb_config_get(c, id, &child) == 0);
            if (v.kind == GB_CONFIG_ARRAY)
                CHECK(!child.key.length);
            else {
                if (j) {
                    uint32_t n =
                        previous.length < child.key.length ? previous.length : child.key.length;
                    int order = n ? memcmp(previous.data, child.key.data, n) : 0;
                    CHECK(order < 0 || (!order && previous.length < child.key.length));
                }
                uint32_t found;
                CHECK(gb_config_find(c, i, child.key, &found) == 0 && found == id);
                previous = child.key;
            }
        }
    }
    CHECK(members == c->count - 1);
    for (uint32_t i = 0; i < c->count; ++i)
        CHECK(seen[i]);
    free(seen);
}

static int cfg_quantity(const char *text, uint64_t *result, bool size)
{
    struct gb_config_value nodes[] = {{.kind = GB_CONFIG_TABLE, .children = {1, 1}},
                                      {.key = GB_BYTES_LITERAL("interval"),
                                       .kind = GB_CONFIG_STRING,
                                       .text = {(const uint8_t *)text, (uint32_t)strlen(text)}}};
    uint32_t capacity = GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + 8 + (uint32_t)strlen(text), length;
    uint8_t *bytes = malloc(capacity);
    CHECK(bytes);
    CHECK(gb_config_encode(bytes, capacity, nodes, 2, 0, &length, nullptr) == 0);
    struct gb_config config;
    CHECK(gb_config_open(&config, (struct gb_bytes){bytes, length}, nullptr) == 0);
    int r =
        size ? gb_config_size_bytes(&config, 1, result) : gb_config_duration_ns(&config, 1, result);
    free(bytes);
    return r;
}

static void test_configuration_wire_and_selection(void)
{
    const struct gb_config_value nodes[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}, .end = 50},
        {.key = GB_BYTES_LITERAL("a"),
         .kind = GB_CONFIG_ARRAY,
         .children = {3, 2},
         .start = 2,
         .end = 25},
        {.key = GB_BYTES_LITERAL("z"),
         .kind = GB_CONFIG_U64,
         .bits = UINT64_MAX,
         .start = 26,
         .end = 40},
        {.kind = GB_CONFIG_STRING, .text = GB_BYTES_LITERAL("é"), .start = 12, .end = 14},
        {.kind = GB_CONFIG_BOOL, .bits = 1, .start = 16, .end = 20}};
    enum { SIZE = 32 + 5 * GB_CONFIG_NODE + 4 };
    uint8_t image[SIZE], expected[SIZE] = {}, bad[SIZE];
    uint32_t length = 0;
    CHECK(gb_config_encode(image, sizeof(image), nodes, 5, 50, &length, nullptr) == 0 &&
          length == sizeof(image));
    memcpy(expected, "GBC1", 4);
    gb_put_u32(expected + 4, 0x10000 | GB_CONFIG_NODE);
    gb_put_u32(expected + 8, SIZE);
    gb_put_u32(expected + 12, 5);
    gb_put_u32(expected + 16, 2);
    gb_put_u32(expected + 20, 2);
    gb_put_u32(expected + 24, 50);
    const uint32_t words[5][6] = {{1, 2, 0, 0, 50, 16},
                                  {3, 2, 0, 2, 25, 17},
                                  {UINT32_MAX, UINT32_MAX, 1, 26, 40, 9},
                                  {0, 2, 2, 12, 14, 1},
                                  {1, 0, 2, 16, 20, 4}};
    for (unsigned i = 0; i < 5; ++i)
        for (unsigned j = 0; j < 6; ++j)
            gb_put_u32(expected + 32 + i * GB_CONFIG_NODE + j * 4, words[i][j]);
    memcpy(expected + SIZE - 4, "azé", 4);
    CHECK(!memcmp(image, expected, sizeof(image)));
    struct gb_config view;
    struct gb_config_error error;
    CHECK(gb_config_open(&view, (struct gb_bytes){image, sizeof(image)}, &error) == 0);
    cfg_invariants(&view);
    uint64_t value;
    CHECK(gb_config_u64(&view, 2, &value) == 0 && value == UINT64_MAX);
    struct gb_config_value s;
    CHECK(gb_config_get(&view, 3, &s) == 0);
    cfg_text_is(s.text, "é");
    uint8_t retained[sizeof(view)];
    memcpy(retained, &view, sizeof(view));
    const struct {
        uint32_t offset, value;
    } corruptions[] = {{0, 0},
                       {4, 0x1001c},
                       {8, SIZE - 1},
                       {12, 0},
                       {12, UINT32_MAX},
                       {28, 1},
                       {32, 0},
                       {32, 2},
                       {36, 4},
                       {32 + GB_CONFIG_NODE, 1},
                       {36 + GB_CONFIG_NODE, UINT32_MAX},
                       {48 + GB_CONFIG_NODE, 51},
                       {52 + GB_CONFIG_NODE, 256},
                       {40 + 2 * GB_CONFIG_NODE, 3},
                       {32 + 3 * GB_CONFIG_NODE, 1},
                       {36 + 3 * GB_CONFIG_NODE, 1},
                       {32 + 4 * GB_CONFIG_NODE, 2}};
    for (size_t i = 0; i < sizeof(corruptions) / sizeof(*corruptions); ++i) {
        memcpy(bad, image, sizeof(bad));
        gb_put_u32(bad + corruptions[i].offset, corruptions[i].value);
        CHECK(gb_config_open(&view, (struct gb_bytes){bad, sizeof(bad)}, &error) < 0);
        CHECK(!memcmp(retained, &view, sizeof(view)) && error.offset < sizeof(bad));
    }
    for (unsigned i = 0; i < sizeof(bad); ++i) {
        memcpy(bad, image, sizeof(bad));
        bad[i] ^= 0xff;
        struct gb_config candidate;
        int r = gb_config_open(&candidate, (struct gb_bytes){bad, sizeof(bad)}, &error);
        if (!r)
            cfg_invariants(&candidate);
        else
            CHECK(error.offset < sizeof(bad));
    }
    struct gb_config_value invalid_nodes[5];
    memcpy(invalid_nodes, nodes, sizeof(nodes));
    invalid_nodes[1].children.first = 1;
    memset(bad, 0xa5, sizeof(bad));
    length = 77;
    CHECK(gb_config_encode(bad, sizeof(bad), invalid_nodes, 5, 50, &length, &error) < 0 &&
          length == 77);
    for (unsigned i = 0; i < sizeof(bad); ++i)
        CHECK(bad[i] == 0xa5);
    CHECK(gb_config_encode(bad, SIZE - 1, nodes, 5, 50, &length, &error) == -GB_EMSGSIZE &&
          length == 77);
    CHECK(gb_config_open(&view, (struct gb_bytes){image, 8}, &error) == -GB_EPROTO);

    const struct {
        const char *text;
        uint64_t value;
    } valid_sizes[] = {{"0B", 0},
                       {"1kB", 1000},
                       {"1KiB", 1024},
                       {"0.5TiB", UINT64_C(1) << 39},
                       {"0.0009765625KiB", 1},
                       {"9007199254740993B", UINT64_C(9007199254740993)},
                       {"18.446744073709551615EB", UINT64_MAX},
                       {"0.000000000000000000867361737988403547205962240695953369140625EiB", 1}};
    for (size_t i = 0; i < sizeof(valid_sizes) / sizeof(*valid_sizes); ++i) {
        uint64_t v = 123;
        CHECK(cfg_quantity(valid_sizes[i].text, &v, true) == 0 && v == valid_sizes[i].value);
    }
    const char *bad_sizes[] = {"1KB",  "0.5B", "1KiB ", "16EiB", "18446744073709551616B",
                               "1e3B", "-1B"};
    for (size_t i = 0; i < sizeof(bad_sizes) / sizeof(*bad_sizes); ++i) {
        uint64_t v = 123;
        CHECK(cfg_quantity(bad_sizes[i], &v, true) < 0 && v == 123);
    }

    const struct {
        const char *text;
        uint64_t value;
    } valid_durs[] = {{"0ns", 0},
                      {"0007ms", 7'000'000},
                      {"2.5s", 2'500'000'000},
                      {"0.0000000000025h", 9},
                      {"0.0000000000003125d", 27},
                      {"1.0000000000000000000000000000000000s", 1'000'000'000},
                      {"18446744073.709551615s", UINT64_MAX},
                      {"1min", 60'000'000'000}};
    for (size_t i = 0; i < sizeof(valid_durs) / sizeof(*valid_durs); ++i) {
        uint64_t v = 0;
        CHECK(cfg_quantity(valid_durs[i].text, &v, false) == 0 && v == valid_durs[i].value);
    }
    const char *bad_durs[] = {"-1s",
                              "+1s",
                              "1e3s",
                              "1.s",
                              ".5s",
                              "1ms ",
                              "1.1ns",
                              "0.0000000001s",
                              "18446744073.709551616s",
                              "18446744073709551616ns"};
    for (size_t i = 0; i < sizeof(bad_durs) / sizeof(*bad_durs); ++i) {
        uint64_t v = 123;
        CHECK(cfg_quantity(bad_durs[i], &v, false) < 0 && v == 123);
    }
    char *long_value = malloc(10005);
    CHECK(long_value);
    long_value[0] = '1';
    long_value[1] = '.';
    memset(long_value + 2, '0', 10000);
    memcpy(long_value + 10002, "s", 2);
    CHECK(cfg_quantity(long_value, &value, false) == 0 && value == 1'000'000'000);
    free(long_value);

    const char sub_source[] =
        "secret password=OUTSIDE_SECRET_9d19a\nprovider alpha {\n"
        "// PRIVATE_COMMENT_bf113\nconfig interval=\"2.5s\" label=\"x\\u{0}é\" { nested { empty; "
        "samples 1 -2 #true #nan (date-time)\"1979-05-27t07:32z\" } } }\n"
        "provider beta { config password=OTHER_MODULE_103fa }\n";
    struct gb_config_image full = {}, exp_img = {};
    struct gb_schema_error syntax;
    struct gb_config source_cfg;
    CHECK(!gb_kdl_config(GB_BYTES_LITERAL(sub_source), 1 << 20, &full, &syntax));
    CHECK(!gb_config_open(&source_cfg, (struct gb_bytes){full.data, full.length}, nullptr));
    uint32_t root = config_key(
        &source_cfg, config_key(&source_cfg, config_key(&source_cfg, 0, "providers"), "alpha"),
        "config");
    CHECK(!gb_config_project(&source_cfg, root, 1 << 20, &exp_img));
    CHECK(!memmem(exp_img.data, exp_img.length, "OUTSIDE_SECRET_9d19a",
                  sizeof("OUTSIDE_SECRET_9d19a") - 1) &&
          !memmem(exp_img.data, exp_img.length, "PRIVATE_COMMENT_bf113",
                  sizeof("PRIVATE_COMMENT_bf113") - 1) &&
          !memmem(exp_img.data, exp_img.length, "OTHER_MODULE_103fa",
                  sizeof("OTHER_MODULE_103fa") - 1));
    struct gb_config cfg;
    CHECK(gb_config_open(&cfg, (struct gb_bytes){exp_img.data, exp_img.length}, nullptr) == 0);
    cfg_invariants(&cfg);
    CHECK(cfg.count == 11 && cfg.origin_limit < sizeof(sub_source) - 1);
    uint32_t id, leaf;
    uint64_t ns;
    CHECK(gb_config_find(&cfg, 0, GB_BYTES_LITERAL("interval"), &id) == 0 &&
          gb_config_duration_ns(&cfg, id, &ns) == 0 && ns == 2'500'000'000);
    CHECK(gb_config_find(&cfg, 0, GB_BYTES_LITERAL("label"), &id) == 0);
    struct gb_config_value cv;
    CHECK(gb_config_get(&cfg, id, &cv) == 0 && cv.text.length == 4 &&
          !memcmp(cv.text.data, "x\0é", 4));
    CHECK(gb_config_find(&cfg, 0, GB_BYTES_LITERAL("nested"), &id) == 0 &&
          gb_config_find(&cfg, id, GB_BYTES_LITERAL("samples"), &id) == 0 &&
          gb_config_child(&cfg, id, 1, &leaf) == 0 &&
          gb_config_u64(&cfg, leaf, &ns) == -GB_ERANGE &&
          gb_config_child(&cfg, id, 4, &leaf) == 0 && gb_config_get(&cfg, leaf, &cv) == 0 &&
          cv.kind == GB_CONFIG_OFFSET_DATETIME);
    cfg_text_is(cv.text, "1979-05-27t07:32z");
    gb_config_image_free(&full);
    CHECK(gb_config_get(&cfg, leaf, &cv) == 0);
    cfg_text_is(cv.text, "1979-05-27t07:32z");
    gb_config_image_free(&exp_img);

    enum { DEPTH = 100000 };
    char *deep_src = malloc(3 * DEPTH + 2);
    CHECK(deep_src);
    for (unsigned i = 0; i < DEPTH; ++i)
        memcpy(deep_src + 2 * i, "x{", 2);
    deep_src[2 * DEPTH] = 'v';
    memset(deep_src + 2 * DEPTH + 1, '}', DEPTH);
    struct gb_bytes deep = {(const uint8_t *)deep_src, 3 * DEPTH + 1};
    CHECK(!gb_kdl_config(deep, 1 << 27, &exp_img, &syntax));
    CHECK(!gb_config_open(&cfg, (struct gb_bytes){exp_img.data, exp_img.length}, nullptr) &&
          cfg.count == DEPTH + 2);
    cfg_invariants(&cfg);
    gb_config_image_free(&exp_img);
    CHECK(gb_kdl_config(deep, 1024, &exp_img, &syntax) == -ENOSPC && !exp_img.data);
    --deep.length;
    CHECK(gb_kdl_config(deep, 1 << 27, &exp_img, &syntax) == -EINVAL && !exp_img.data);
    free(deep_src);

    const char *sel_inputs[3] = {"a { x { - 1; - 2; - z=a }; (array)y }; b { - v=#true { u q=2 r=é "
                                 "}; - v=#false { u q=4 } }; c",
                                 "first { x (date-time)\"1979-05-27T07:32Z\"; nested a=earlier { "
                                 "deep value=secret } }; second { x { - { (array)- 1 }; - 2 } }",
                                 nullptr};
    char *gen_sel = nullptr;
    size_t gen_len;
    FILE *f = open_memstream(&gen_sel, &gen_len);
    CHECK(f);
    fputs("a {\n", f);
    for (unsigned i = 0; i < 40; ++i)
        fprintf(f, "- { x { - %u; - y=value-%u { z #true #false } } }\n", i, i);
    fputs("}\n", f);
    CHECK(!fclose(f));
    sel_inputs[2] = gen_sel;
    for (unsigned sidx = 0; sidx < 3; ++sidx) {
        struct gb_config_image whole = {};
        CHECK(!gb_kdl_config(source_bytes(sel_inputs[sidx]), 1 << 27, &whole, &syntax) &&
              !gb_config_open(&cfg, (struct gb_bytes){whole.data, whole.length}, nullptr));
        uint32_t *queue = malloc(cfg.count * sizeof(*queue));
        CHECK(queue);
        queue[0] = 0;
        uint32_t used = 1;
        for (uint32_t i = 0; i < used; ++i) {
            struct gb_config_image act = {};
            struct gb_config_selection selection;
            CHECK(!gb_config_select(&cfg, queue[i], &selection) &&
                  !gb_config_project(&cfg, queue[i], selection.length, &act));
            struct gb_config selected;
            CHECK(!gb_config_open(&selected, (struct gb_bytes){act.data, act.length}, nullptr));
            /* Walk the original subtree and the independent projected image together. */
            uint32_t *original = malloc(selected.count * sizeof(*original));
            CHECK(original);
            original[0] = queue[i];
            for (uint32_t k = 0; k < selected.count; ++k) {
                struct gb_config_value x, y;
                CHECK(!gb_config_get(&cfg, original[k], &x) && !gb_config_get(&selected, k, &y) &&
                      x.kind == y.kind && x.start == y.start && x.end == y.end &&
                      (k ? x.key.length == y.key.length &&
                               !memcmp(x.key.data, y.key.data, y.key.length)
                         : !y.key.length));
                if (x.kind == GB_CONFIG_TABLE || x.kind == GB_CONFIG_ARRAY) {
                    CHECK(x.children.count == y.children.count);
                    for (uint32_t j = 0; j < y.children.count; ++j)
                        original[y.children.first + j] = x.children.first + j;
                } else if (x.kind == GB_CONFIG_STRING ||
                           (x.kind >= GB_CONFIG_DATE && x.kind <= GB_CONFIG_OFFSET_DATETIME))
                    CHECK(x.text.length == y.text.length &&
                          !memcmp(x.text.data, y.text.data, y.text.length));
                else
                    CHECK(x.bits == y.bits);
            }
            free(original);
            uint8_t *held_ptr = act.data;
            CHECK(gb_config_project(&cfg, queue[i], selection.length, &act) == -EINVAL &&
                  act.data == held_ptr);
            gb_config_image_free(&act);
            CHECK(gb_config_project(&cfg, queue[i], selection.length - 1, &act) == -ENOSPC &&
                  !act.data);
            uint8_t *small = malloc(selection.length);
            CHECK(small);
            memset(small, 0xa5, selection.length);
            CHECK(gb_config_write_selection(&selection, small, selection.length - 1) == -EMSGSIZE);
            for (uint32_t j = 0; j < selection.length; ++j)
                CHECK(small[j] == 0xa5);
            CHECK(gb_config_write_selection(&selection, whole.data, whole.length) == -EINVAL);
            uint8_t *storage = malloc((size_t)selection.length + sizeof(selection) + 8);
            CHECK(storage);
            struct gb_config_selection *aliased = (void *)(storage + 8);
            memcpy(aliased, &selection, sizeof(selection));
            CHECK(gb_config_write_selection(aliased, storage, selection.length) == -EINVAL &&
                  !memcmp(aliased, &selection, sizeof(selection)));
            CHECK(gb_config_write_selection(aliased, storage + 9, selection.length) == -EINVAL &&
                  !memcmp(aliased, &selection, sizeof(selection)));
            free(storage);
            free(small);
            struct gb_config_value v;
            CHECK(!gb_config_get(&cfg, queue[i], &v));
            if (v.kind == GB_CONFIG_TABLE || v.kind == GB_CONFIG_ARRAY)
                for (uint32_t j = 0; j < v.children.count; ++j) {
                    CHECK(used < cfg.count);
                    queue[used++] = v.children.first + j;
                }
        }
        CHECK(used == cfg.count);
        free(queue);
        gb_config_image_free(&whole);
    }
    free(gen_sel);
}

static void test_configuration_export_faults(void)
{
    char *source = nullptr;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    fputs("options { values {\n", f);
    for (unsigned i = 0; i < 3000; ++i)
        fprintf(f, "- label=value-%u number=%u\n", i, i);
    fputs("} }\n", f);
    CHECK(!fclose(f));
    struct gb_schema_error error;
    struct gb_bytes input = source_bytes(source);
    cs_hook_malloc = true;
    cs_max_live = 8;
    cs_calls = cs_live = cs_retained = cs_peak = 0;
    cs_fail_at = SIZE_MAX;
    struct gb_config_image image = {};
    CHECK(gb_kdl_config(input, 1 << 27, &image, &error) == 0);
    size_t needed = cs_peak, total = cs_calls;
    CHECK(total > 4 && cs_retained == image.length && cs_live == 1);
    struct gb_config view;
    CHECK(gb_config_open(&view, (struct gb_bytes){image.data, image.length}, nullptr) == 0);
    struct gb_config_image held = image;
    CHECK(gb_kdl_config(input, 1 << 27, &image, &error) == -EINVAL && image.data == held.data &&
          image.length == held.length);
    gb_config_image_free(&image);
    CHECK(!cs_live && !cs_retained);
    for (size_t failure = 0; failure < total; ++failure) {
        cs_fail_at = failure;
        cs_calls = 0;
        cs_peak = 0;
        CHECK(gb_kdl_config(input, 1 << 27, &image, &error) == -ENOMEM && !image.data &&
              !image.length && !cs_live && !cs_retained);
    }
    cs_fail_at = SIZE_MAX;
    cs_calls = 0;
    cs_peak = 0;
    CHECK(gb_kdl_config(input, needed - 1, &image, &error) == -ENOSPC && !image.data && !cs_live &&
          cs_peak <= needed - 1);
    CHECK(gb_kdl_config(input, needed, &image, &error) == 0 && cs_peak == needed);
    gb_config_image_free(&image);
    CHECK(!cs_live && !cs_retained);
    cs_hook_malloc = false;
    cs_max_live = 512;
    free(source);
}

/* ---- 5. Prepared GDC1 memfd artifacts & syscall/adoption faults ---------- */

static void prep_same(struct gb_bytes a, struct gb_bytes b)
{
    CHECK(a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length)));
}

static void prep_compare(const struct gb_declarations *a, const struct gb_declarations *b)
{
    CHECK(gb_declarations_provider_count(a) == gb_declarations_provider_count(b) &&
          gb_declarations_view_count(a) == gb_declarations_view_count(b) &&
          gb_declarations_node_count(a) == gb_declarations_node_count(b) &&
          gb_declarations_output_count(a) == gb_declarations_output_count(b) &&
          gb_declarations_alias_count(a) == gb_declarations_alias_count(b));
    prep_same(gb_declarations_input(a)->image, gb_declarations_input(b)->image);
    const struct gb_keyboard_limits *keyboard = &gb_declarations_runtime(a)->keyboard;
    CHECK(keyboard->batch_keys == 13 && keyboard->output_bytes == 8192 &&
          gb_declarations_runtime(a)->composition_bytes == 32768 &&
          gb_declarations_runtime(b)->composition_bytes == 32768 &&
          !memcmp(keyboard, &gb_declarations_runtime(b)->keyboard, sizeof(*keyboard)));
    for (uint32_t i = 0; i < gb_declarations_provider_count(a); ++i) {
        const struct gb_decl_provider *p = gb_declarations_provider(a, i),
                                      *q = gb_declarations_provider(b, i);
        CHECK(p->source == q->source && p->module == q->module && p->config == q->config &&
              p->grants == q->grants && p->limits == q->limits && p->scope == q->scope &&
              p->start == q->start);
        const struct gb_decl_provider_plan *x = gb_declarations_provider_plan(a, i),
                                           *y = gb_declarations_provider_plan(b, i);
        CHECK(x->limits.capabilities == y->limits.capabilities &&
              x->limits.address_bytes == y->limits.address_bytes &&
              x->limits.icu_bytes == y->limits.icu_bytes &&
              x->limits.startup_timeout_ns == 35'000'000'001 &&
              x->limits.startup_timeout_ns == y->limits.startup_timeout_ns &&
              x->limits.calendar_work == y->limits.calendar_work &&
              x->restart.max_attempts == y->restart.max_attempts &&
              x->restart.disabled == y->restart.disabled &&
              x->restart.initial_backoff_ns == y->restart.initial_backoff_ns &&
              x->grant_count == y->grant_count);
        for (uint32_t grant = 0; grant < x->grant_count; ++grant) {
            const struct gb_decl_grant *ga = gb_declarations_provider_grant(a, i, grant);
            const struct gb_decl_grant *gb = gb_declarations_provider_grant(b, i, grant);
            CHECK(ga && gb && ga->kind == gb->kind && ga->location == gb->location &&
                  ga->writable == gb->writable);
            if (gb_decl_file_grant(ga->kind)) {
                CHECK(ga->file.max_bytes == gb->file.max_bytes &&
                      ga->file.path_source == gb->file.path_source &&
                      ga->file.seed_source == gb->file.seed_source &&
                      ga->file.seed_length == gb->file.seed_length &&
                      ga->file.seed_location == gb->file.seed_location &&
                      !strcmp(gb_declarations_file_path(a, i, grant),
                              gb_declarations_file_path(b, i, grant)));
                const char *sa = gb_declarations_file_seed_path(a, i, grant);
                const char *sb = gb_declarations_file_seed_path(b, i, grant);
                CHECK((sa == nullptr) == (sb == nullptr));
                if (sa)
                    CHECK(!strcmp(sa, sb) && !strcmp(sa, "workspace/workspace.ext4") &&
                          ga->file.seed_location == GB_PATH_BUNDLE);
            }
            const struct gb_decl_image *left = gb_declarations_image(a, i, grant);
            const struct gb_decl_image *right = gb_declarations_image(b, i, grant);
            CHECK((left == nullptr) == (right == nullptr));
            if (left)
                CHECK(!memcmp(left, right, sizeof(*left)));
        }
    }
    for (uint32_t i = 0; i < gb_declarations_view_count(a); ++i) {
        const struct gb_decl_view *p = gb_declarations_view(a, i), *q = gb_declarations_view(b, i);
        CHECK(p->source == q->source && p->root == q->root && p->first == q->first &&
              p->count == q->count && p->requires_row == q->requires_row &&
              p->interactive == q->interactive && p->pointer_actions == q->pointer_actions &&
              gb_declarations_dependencies(a)[i] == gb_declarations_dependencies(b)[i]);
    }
    CHECK(gb_declarations_action_count(a) == gb_declarations_action_count(b));
    for (uint32_t i = 0; i < gb_declarations_action_count(a); ++i)
        CHECK(!memcmp(gb_declarations_action(a, i), gb_declarations_action(b, i),
                      sizeof(struct gb_decl_action)));
    for (uint32_t i = 0; i < gb_declarations_node_count(a); ++i) {
        const struct gb_decl_node *p = gb_declarations_node(a, i), *q = gb_declarations_node(b, i);
        CHECK(p->source == q->source && p->parent == q->parent &&
              p->subtree_end == q->subtree_end && p->style == q->style &&
              p->actions == q->actions && p->when_plan == q->when_plan &&
              p->when_flags == q->when_flags && p->kind == q->kind && p->flags == q->flags &&
              gb_declarations_reduction(a)[i] == gb_declarations_reduction(b)[i]);
        struct gb_decl_node_when wa = {}, wb = {};
        int war = gb_declarations_node_when(a, i, &wa);
        int wbr = gb_declarations_node_when(b, i, &wb);
        CHECK(war == wbr);
        if (war == 1) {
            CHECK(wa.negate == wb.negate && wa.source.provider == wb.source.provider &&
                  wa.source.table == wb.source.table && wa.origin == wb.origin &&
                  !memcmp(&wa.cell, &wb.cell, sizeof(wa.cell)));
            prep_same(wa.column, wb.column);
        }
    }
    struct gb_glob_workspace *wa = nullptr, *wb = nullptr;
    struct gb_output_effective ea = {}, eb = {};
    const struct gb_bytes names[] = {GB_BYTES_LITERAL("DP-1"), GB_BYTES_LITERAL("DP-9"),
                                     GB_BYTES_LITERAL("écran-β")};
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_output_identity identity = {.name = names[i]};
        CHECK(gb_declarations_resolve(a, GB_BYTES_LITERAL("main"), &identity, &wa, 1 << 20, &ea) ==
                  0 &&
              gb_declarations_resolve(b, GB_BYTES_LITERAL("main"), &identity, &wb, 1 << 20, &eb) ==
                  0);
        CHECK(ea.height == eb.height && ea.width == eb.width && ea.view == eb.view &&
              ea.ui_scale == eb.ui_scale && ea.style_count == eb.style_count &&
              !memcmp(ea.winners, eb.winners, sizeof(ea.winners)));
        prep_same(ea.bar, eb.bar);
        for (unsigned k = 0; k < 2; ++k)
            prep_same(ea.node_paths[k], eb.node_paths[k]);
        CHECK(ea.configure_timeout_ns == eb.configure_timeout_ns &&
              eb.configure_timeout_ns == (i < 2 ? 0 : UINT64_C(5000000001)));
    }
    gb_output_effective_destroy(&ea);
    gb_output_effective_destroy(&eb);
    gb_glob_workspace_destroy(&wa);
    gb_glob_workspace_destroy(&wb);
}

static void test_configuration_prepared(void)
{
    const char source[] =
        "schema 1\n"
        "runtime arena_bytes=\"48MiB\" buffers=4 { keyboard batch_keys=13 output_bytes=\"8KiB\" "
        "composition_bytes=\"32KiB\" }\n"
        "alias primary name=DP-1\n"
        "theme font_size=13\n"
        "provider cpu module=cpu.wasm scope=output start=on-demand {\n"
        "    config interval=\"1s\"\n"
        "    restart max_attempts=6 initial_backoff=\"200ms\"\n"
        "    (array)imports bar.calendar\n"
        "    limits address_space_bytes=\"3GiB\" icu_heap_bytes=\"24MiB\" calendar_work=9 "
        "startup_timeout=\"35.000000001s\"\n"
        "    grants {\n"
        "        pixels kind=image-decode { config allocation_bytes=\"1MiB\" "
        "worker_bytes=\"128KiB\" files=7 chunk_bytes=\"17B\" timeout=\"123ms\" }\n"
        "        disk kind=block { config path=\"guest/workspace.ext4\" "
        "seed=\"bundle:workspace/workspace.ext4\" writable=#true chunk_bytes=\"64KiB\" }\n"
        "    }\n"
        "}\n"
        "view pop type=text {\n"
        "    source provider=cpu table=cpu row=current\n"
        "    parts { - column=busy }\n"
        "    actions {\n"
        "        click provider=cpu action=pick close_popup=closes {\n"
        "            source provider=cpu table=cpu row=current\n"
        "            when field=busy\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view row type=text {\n"
        "    source provider=cpu table=cpu row=current\n"
        "    parts { - column=busy }\n"
        "    when field=busy negate=#true\n"
        "    actions {\n"
        "        secondary-press {\n"
        "            - popup=pop size=auto row=current {\n"
        "                when field=has_menu { source provider=cpu table=cpu row=current }\n"
        "                ready_when field=ready { source provider=cpu table=menu row=0 }\n"
        "                on_open provider=cpu action=open {\n"
        "                    source provider=cpu table=cpu row=current\n"
        "                    args { x @event=screen_x }\n"
        "                }\n"
        "                on_close provider=cpu action=close {\n"
        "                    source provider=cpu table=cpu row=current\n"
        "                    args { id @row_id=#true }\n"
        "                }\n"
        "                open_while field=open { source provider=cpu table=menu row=0 }\n"
        "            }\n"
        "            - provider=cpu action=ctx\n"
        "        }\n"
        "    }\n"
        "}\n"
        "view main layout=row {\n"
        "    repeat {\n"
        "        source provider=cpu table=cpu\n"
        "        column {\n"
        "            use row\n"
        "            text sep when=is_sep\n"
        "        }\n"
        "    }\n"
        "    image { config path=a.png }\n"
        "    image {\n"
        "        source provider=cpu table=cpu\n"
        "        config column=icon representation=2\n"
        "    }\n"
        "    provider cpu { config x=1 }\n"
        "}\n"
        "output view=main height=30 ui_scale=auto render_node=\"/dev/dri/by-path/card-a-render\" "
        "sample_node=\"/dev/dri/card2\" configure_timeout=\"5.000000001s\" { style opacity=0.8 }\n"
        "output render_node=auto height=40 ui_scale=2.0 configure_timeout=0 { match "
        "name=\"DP-[0-9]\" }\n"
        "output width=900 { match name=\"écran-?\" }\n";
    struct gb_bytes bytes = {(const uint8_t *)source, sizeof(source) - 1};
    struct gb_schema_error error;
    int fd;
    CHECK(gb_declarations_prepare_file(&fd, bytes, 1 << 26, &error) == 0 && fd >= 0 &&
          !error.error);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(source));
    CHECK(pwrite(fd, "x", 1, 0) == -1 && errno == EPERM);
    struct gb_declarations *mapped, *second;
    CHECK(gb_declarations_map_trusted(&mapped, fd, 1) == -ENOSPC && !mapped);
    CHECK(gb_declarations_map_trusted(&mapped, fd, 1 << 26) == 0);
    size_t exact = gb_declarations_allocation(mapped);
    CHECK(gb_declarations_map_trusted(&second, fd, exact - 1) == -ENOSPC && !second);
    CHECK(gb_declarations_map_trusted(&second, fd, exact) == 0);
    gb_declarations_destroy(&second);

    struct gb_schema_error syntax;
    struct gb_config_image image = {};
    struct gb_config typed;
    struct gb_declarations *direct;
    CHECK(gb_kdl_config((struct gb_bytes){(const uint8_t *)source, sizeof(source) - 1}, 1 << 26,
                        &image, &syntax) == 0 &&
          gb_config_open(&typed, (struct gb_bytes){image.data, image.length}, nullptr) == 0 &&
          gb_declarations_compile(&direct, &typed, 1 << 26, &error) == 0);
    prep_compare(direct, mapped);
    prep_same(gb_declarations_source(mapped), bytes);

    uint8_t *file = malloc((size_t)st.st_size), *again = malloc((size_t)st.st_size);
    CHECK(file && again && pread(fd, file, (size_t)st.st_size, 0) == st.st_size && close(fd) == 0);
    /* The bit flip at offset 4 below turns this into the retired boolean popup format. */
    CHECK(gb_get_u32(file + 4) == 37);
    CHECK(gb_declarations_prepare_file(&fd, bytes, 1 << 26, &error) == 0 &&
          pread(fd, again, (size_t)st.st_size, 0) == st.st_size &&
          !memcmp(file, again, (size_t)st.st_size) && close(fd) == 0);
    const unsigned corrupt[] = {0, 4, 8, 12, 16, 24, 36, 80, 84};
    for (unsigned i = 0; i < sizeof(corrupt) / sizeof(*corrupt); ++i) {
        fd = memfd_create("bad-geometry", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        CHECK(fd >= 0);
        uint8_t mask = corrupt[i] == 4 ? 1 : 0x80;
        file[corrupt[i]] ^= mask;
        CHECK(write(fd, file, (size_t)st.st_size) == st.st_size);
        file[corrupt[i]] ^= mask;
        CHECK(gb_declarations_map_trusted(&second, fd, 1 << 26) == -EPERM && !second);
        CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ==
              0);
        CHECK(gb_declarations_map_trusted(&second, fd, 1 << 26) == -EPROTO && !second);
        CHECK(close(fd) == 0);
    }
    free(file);
    free(again);
    prep_compare(direct, mapped);
    CHECK(gb_declarations_same_provider(direct, 0, mapped, 0));
    gb_declarations_destroy(&direct);
    gb_config_image_free(&image);
    gb_declarations_destroy(&mapped);

    const char *variants[] = {"schema 1\n"
                              "provider p module=m.wasm { grants { d kind=block { config "
                              "path=d.ext4 seed=bundle:s.ext4 writable=#true } } }\n"
                              "view a type=text text=x\n"
                              "output view=a\n",
                              "schema 1\n"
                              "provider p module=m.wasm { grants { d kind=block { config "
                              "path=d.ext4 seed=s.ext4 writable=#true } } }\n"
                              "view a type=text text=x\n"
                              "output view=a\n",
                              "schema 1\n"
                              "provider p module=m.wasm { grants { d kind=block { config "
                              "path=d.ext4 writable=#true } } }\n"
                              "view a type=text text=x\n"
                              "output view=a\n"};
    struct gb_declarations *ds[3] = {};
    for (unsigned k = 0; k < 3; ++k) {
        CHECK(gb_declarations_prepare_file(
                  &fd,
                  (struct gb_bytes){(const uint8_t *)variants[k], (uint32_t)strlen(variants[k])},
                  1 << 20, &error) == 0 &&
              gb_declarations_map_trusted(&ds[k], fd, 1 << 20) == 0 && close(fd) == 0);
    }
    CHECK(gb_declarations_same_provider(ds[0], 0, ds[0], 0) &&
          !gb_declarations_same_provider(ds[0], 0, ds[1], 0) &&
          !gb_declarations_same_provider(ds[0], 0, ds[2], 0) &&
          !gb_declarations_same_provider(ds[1], 0, ds[2], 0));
    for (unsigned k = 0; k < 3; ++k)
        gb_declarations_destroy(&ds[k]);
}

static void test_configuration_prepared_faults(void)
{
    const struct gb_bytes source = GB_BYTES_LITERAL("schema 1\n"
                                                    "view main type=text text=value\n"
                                                    "output view=main { match name=DP-* }\n");
    unsigned before = open_descriptor_count();
    struct gb_schema_error error;
    int fd;

    cs_prep_publish_active = true;
    cs_prep_calls = 0;
    cs_prep_fail_at = SIZE_MAX;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0);
    size_t production_calls = cs_prep_calls;
    CHECK(close(fd) == 0 && production_calls == 3);
    for (size_t i = 0; i < production_calls; ++i) {
        cs_prep_calls = 0;
        cs_prep_fail_at = i;
        CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == -EIO && fd == -1 &&
              error.error == -EIO && open_descriptor_count() == before);
    }
    cs_prep_fail_at = SIZE_MAX;
    cs_zero_write = true;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == -EIO && fd == -1 &&
          open_descriptor_count() == before);
    cs_short_writes = true;
    cs_interrupted = false;
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0 && cs_interrupted);
    cs_short_writes = false;
    cs_prep_publish_active = false;

    cs_prep_adopt_active = true;
    struct gb_declarations *d;
    cs_prep_calls = cs_mappings = cs_unmappings = 0;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 20) == 0 && cs_mappings == 1 && !cs_unmappings);
    size_t adoption_calls = cs_prep_calls;
    gb_declarations_destroy(&d);
    for (size_t i = 0; i < adoption_calls; ++i) {
        cs_prep_calls = cs_mappings = cs_unmappings = 0;
        cs_prep_fail_at = i;
        int result = gb_declarations_map_trusted(&d, fd, 1 << 20);
        CHECK(result < 0 && !d && cs_mappings == cs_unmappings &&
              open_descriptor_count() == before + 1);
    }
    cs_prep_fail_at = SIZE_MAX;
    cs_prep_adopt_active = false;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 20) == 0 && close(fd) == 0);
    gb_declarations_destroy(&d);
    CHECK(open_descriptor_count() == before);
}

/* ---- 6. Configuration service (live worker + fault injection + load) ----- */

enum cs_wait_for { CS_READY, CS_RESULT, CS_CLOSED };

static void cs_await(struct gb_reactor *r, struct gb_configuration_service *s,
                     enum cs_wait_for wanted)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_configuration_status status;
        CHECK(test_now() < end && gb_configuration_progress(s) == 0 &&
              gb_configuration_status(s, &status) == 0);
        if (wanted == CS_READY    ? status.ready
            : wanted == CS_RESULT ? status.result_pending
                                  : status.closed)
            return;
        CHECK(!status.closed);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void test_configuration_service_live(void)
{
    static constexpr char source[] = "schema 1\n"
                                     "view main type=text text=hello\n"
                                     "output view=main height=30\n"
                                     "output height=40 { match name=\"DP-[0-9]\" }\n";
    char exe[PATH_MAX];
    gb_test_build_path(exe, sizeof(exe), "libexec/gaybar-configure");
    unsigned before = open_descriptor_count();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_preparer_limits limits = {.artifact_bytes = 1 << 26,
                                        .max_input_bytes = 1 << 20,
                                        .max_output_bytes = GB_CONFIGURATION_REPLY};
    struct gb_configuration_service *s;
    CHECK(gb_configuration_start(&s, r, 11, exe, &limits, test_deadline()) == 0);
    uint64_t sequence = 123;
    CHECK(gb_configuration_submit(s, GB_BYTES_LITERAL(source), 1 << 26, test_deadline(),
                                  &sequence) == -EBUSY &&
          sequence == 123);
    cs_await(r, s, CS_READY);
    struct gb_declarations *held = nullptr;
    for (unsigned i = 0; i < 6; ++i) {
        struct gb_bytes body = i == 1   ? GB_BYTES_LITERAL("[broken")
                               : i == 2 ? GB_BYTES_LITERAL("schema 1\n"
                                                           "view main use=missing\n"
                                                           "output view=main\n")
                                        : GB_BYTES_LITERAL(source);
        size_t budget = i == 3 ? 1 : 1 << 26;
        CHECK(gb_configuration_submit(s, body, 0, test_deadline(), &sequence) == -EINVAL);
        CHECK(gb_configuration_submit(s, body, (size_t)limits.artifact_bytes + 1, test_deadline(),
                                      &sequence) == -EPERM);
        CHECK(gb_configuration_submit(s, body, budget, test_now() - 1, &sequence) == -ETIMEDOUT);
        CHECK(gb_configuration_submit(s, body, budget, test_deadline(), &sequence) == 0);
        uint64_t rejected = 999;
        CHECK(gb_configuration_submit(s, body, budget, test_deadline(), &rejected) == -EBUSY &&
              rejected == 999);
        cs_await(r, s, CS_RESULT);
        CHECK(gb_configuration_submit(s, body, budget, test_deadline(), &rejected) == -EBUSY);
        if (i == 5) {
            CHECK(gb_configuration_stop(s, test_deadline()) == 0);
            cs_await(r, s, CS_CLOSED);
            CHECK(gb_configuration_destroy(&s) == -EBUSY);
        }
        struct gb_configuration_result result;
        CHECK(gb_configuration_next(s, &result) == 1 && result.sequence == sequence);
        if (i >= 1 && i <= 3) {
            CHECK(result.error.error < 0 && result.error.start <= result.error.end &&
                  result.error.end <= body.length && result.error.message[0] &&
                  !result.declarations && gb_declarations_node_count(held) == 1);
        } else {
            CHECK(!result.error.error && result.declarations &&
                  gb_declarations_node_count(result.declarations) == 1);
            if (!i)
                held = result.declarations;
            else
                gb_declarations_destroy(&result.declarations);
        }
        CHECK(gb_configuration_next(s, &result) == 0);
    }
    CHECK(gb_configuration_destroy(&s) == 0);
    struct gb_glob_workspace *workspace = nullptr;
    struct gb_output_effective effective = {};
    struct gb_output_identity output = {.name = GB_BYTES_LITERAL("DP-4")};
    CHECK(gb_declarations_resolve(held, GB_BYTES_LITERAL("main"), &output, &workspace, 1 << 20,
                                  &effective) == 0 &&
          effective.height == 40);
    gb_output_effective_destroy(&effective);
    gb_glob_workspace_destroy(&workspace);
    gb_declarations_destroy(&held);
    CHECK(gb_configuration_start(&s, r, 12, exe, &limits, test_deadline()) == 0);
    cs_await(r, s, CS_READY);
    CHECK(gb_configuration_submit(s, GB_BYTES_LITERAL(source), 1 << 26, test_deadline(),
                                  &sequence) == 0);
    CHECK(gb_configuration_abort(s, -ECANCELED) == 0);
    cs_await(r, s, CS_CLOSED);
    struct gb_configuration_result canceled;
    CHECK(gb_configuration_next(s, &canceled) == 1 && canceled.error.error == -ECANCELED &&
          !canceled.declarations);
    CHECK(gb_configuration_destroy(&s) == 0);
    CHECK(gb_reactor_destroy(&r) == 0 && open_descriptor_count() == before);
}

static uint8_t cs_reply[GB_CONFIGURATION_REPLY];

static struct gb_configuration_service *cs_svc_fresh(int ro_fd, bool descriptor_input)
{
    cs_head = cs_count = cs_aborts = cs_takes = 0;
    CHECK(cs_resource == -1);
    cs_adoption_error = 0;
    cs_start_error = 0;
    cs_partial_start = false;
    struct gb_preparer_limits limits = {.artifact_bytes = 1 << 20,
                                        .max_input_bytes = 100 + GB_CONFIGURATION_PREFIX,
                                        .max_output_bytes = GB_CONFIGURATION_REPLY};
    struct gb_configuration_service *s = nullptr;
    CHECK(gb_configuration_start(&s, (void *)cs_notices, 7, "/trusted", &limits, test_deadline()) ==
              0 &&
          s != nullptr);
    cs_notices[cs_count++] = (struct gb_worker_notice){.kind = GB_WORKER_NOTICE_READY};
    CHECK(gb_configuration_progress(s) == 0);
    static const uint8_t dummy_100[100] = {};
    uint64_t seq = 0;
    if (descriptor_input)
        CHECK(gb_configuration_submit_fd(s, ro_fd, 1 << 20, test_deadline(), &seq) == 0 &&
              seq == 9);
    else
        CHECK(gb_configuration_submit(s, (struct gb_bytes){dummy_100, sizeof(dummy_100)}, 1 << 20,
                                      test_deadline(), &seq) == 0 &&
              seq == 9);
    cs_head = cs_count = 0;
    memset(cs_reply, 0, sizeof(cs_reply));
    gb_put_u32(cs_reply, sizeof(cs_reply) - 4);
    gb_put_u32(cs_reply + 4, (uint32_t)-EILSEQ);
    gb_put_u32(cs_reply + 8, 4);
    gb_put_u32(cs_reply + 12, 4);
    gb_put_u32(cs_reply + 208, 100);
    return s;
}

static void cs_enqueue(enum gb_worker_notice_kind kind, int status)
{
    CHECK(cs_count < 8);
    cs_notices[cs_count++] = (struct gb_worker_notice){.kind = kind,
                                                       .status = status,
                                                       .sequence = 9,
                                                       .bytes = cs_reply,
                                                       .length = sizeof(cs_reply),
                                                       .records = 1};
}

static void cs_closed_failure(struct gb_configuration_service **handle, int expected)
{
    struct gb_configuration_service *s = *handle;
    struct gb_configuration_status st;
    struct gb_configuration_result result;
    CHECK(gb_configuration_status(s, &st) == 0 && st.busy && !st.result_pending && st.closing &&
          !st.closed && gb_configuration_next(s, &result) == 0);
    cs_enqueue(GB_WORKER_NOTICE_CLOSED, expected);
    CHECK(gb_configuration_progress(s) == 0 && gb_configuration_status(s, &st) == 0 && st.closed &&
          !st.busy && st.result_pending && gb_configuration_next(s, &result) == 1 &&
          result.error.error == expected && result.sequence == 9 && !result.declarations);
    CHECK(gb_configuration_destroy(handle) == 0 && !*handle);
}

static int cs_image_fd(void)
{
    struct gb_schema_error error;
    int fd;
    struct gb_bytes source = GB_BYTES_LITERAL("schema 1\n"
                                              "view main type=text text=value\n"
                                              "output view=main\n");
    CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0);
    gb_put_u32(cs_reply + 208, source.length);
    gb_put_u32(cs_reply + 4, 0);
    gb_put_u32(cs_reply + 8, 0);
    gb_put_u32(cs_reply + 12, 0);
    return fd;
}

static void test_configuration_service_faults(void)
{
    int ro_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(ro_fd >= 0);
    cs_svc_fault_active = true;
    for (unsigned mode = 0; mode < 13; ++mode) {
        struct gb_configuration_service *s = cs_svc_fresh(ro_fd, mode == 11 || mode == 12);
        cs_enqueue(GB_WORKER_NOTICE_RESULT, 0);
        struct gb_worker_notice *n = &cs_notices[0];
        switch (mode) {
        case 0:
            ++n->sequence;
            break;
        case 1:
            n->length = 207;
            break;
        case 2:
            n->records = 2;
            break;
        case 3:
            gb_put_u32(cs_reply, 203);
            break;
        case 4:
            gb_put_u32(cs_reply + 4, 1);
            break;
        case 5:
            gb_put_u32(cs_reply + 8, 101);
            break;
        case 6:
            n->has_resource = true;
            break;
        case 7:
            gb_put_u32(cs_reply + 4, 0);
            n->has_resource = true;
            break;
        case 8:
            gb_put_u32(cs_reply + 4, 0);
            break;
        case 9:
            n->status = -EIO;
            break;
        case 10:
            gb_put_u32(cs_reply + 208, 99);
            break;
        case 11:
            gb_put_u32(cs_reply + 208, 101);
            break;
        case 12:
            gb_put_u32(cs_reply + 208, 3);
            break;
        }
        CHECK(gb_configuration_progress(s) == 0 && cs_aborts == 1 && !cs_takes);
        cs_closed_failure(&s, -EPROTO);
    }
    for (unsigned mode = 0; mode < 5; ++mode) {
        struct gb_configuration_service *s = cs_svc_fresh(ro_fd, true);
        cs_resource = cs_image_fd();
        int fd = cs_resource;
        cs_enqueue(GB_WORKER_NOTICE_RESULT, 0);
        cs_notices[0].has_resource = true;
        if (mode == 0)
            cs_adoption_error = -EPROTO;
        else if (mode == 1)
            cs_adoption_error = -ENOMEM;
        else if (mode == 2)
            cs_adoption_error = -EPERM;
        else if (mode == 4)
            gb_put_u32(cs_reply + 208, gb_get_u32(cs_reply + 208) + 1);
        CHECK(gb_configuration_progress(s) == 0 && cs_takes == 1 && cs_resource == -1 &&
              fcntl(fd, F_GETFD) == -1 && errno == EBADF);
        if (mode == 0 || mode == 2 || mode == 4) {
            cs_closed_failure(&s, mode == 2 ? -EPERM : -EPROTO);
            continue;
        }
        struct gb_configuration_status st;
        CHECK(gb_configuration_status(s, &st) == 0 && !st.busy && st.result_pending && !st.closing);
        if (mode == 3) {
            cs_enqueue(GB_WORKER_NOTICE_FAILED, -ECHILD);
            cs_enqueue(GB_WORKER_NOTICE_CLOSED, -ECHILD);
            CHECK(gb_configuration_progress(s) == 0 && gb_configuration_status(s, &st) == 0 &&
                  st.closed && st.result_pending);
        }
        struct gb_configuration_result result;
        CHECK(gb_configuration_next(s, &result) == 1 &&
              result.error.error == (mode == 1 ? -ENOMEM : 0));
        if (mode == 3) {
            CHECK(gb_declarations_node_count(result.declarations) == 1);
            gb_declarations_destroy(&result.declarations);
        } else {
            CHECK(!result.declarations);
            cs_enqueue(GB_WORKER_NOTICE_CLOSED, 0);
            CHECK(gb_configuration_progress(s) == 0);
        }
        CHECK(gb_configuration_destroy(&s) == 0);
    }
    struct gb_configuration_service *s = cs_svc_fresh(ro_fd, false);
    cs_enqueue(GB_WORKER_NOTICE_FAILED, -ETIMEDOUT);
    CHECK(gb_configuration_progress(s) == 0 && cs_aborts == 1);
    cs_closed_failure(&s, -ETIMEDOUT);
    for (unsigned partial = 0; partial < 2; ++partial) {
        cs_head = cs_count = cs_aborts = cs_takes = 0;
        cs_start_error = -ENOMEM;
        cs_partial_start = partial;
        struct gb_preparer_limits limits = {1 << 20, 1024, GB_CONFIGURATION_REPLY};
        struct gb_configuration_service *p;
        CHECK(gb_configuration_start(&p, (void *)cs_notices, 7, "/trusted", &limits,
                                     test_deadline()) == -ENOMEM &&
              !!p == !!partial);
        if (p) {
            CHECK(gb_configuration_destroy(&p) == -EBUSY);
            cs_enqueue(GB_WORKER_NOTICE_CLOSED, -ENOMEM);
            CHECK(gb_configuration_progress(p) == 0 && gb_configuration_destroy(&p) == 0 && !p);
        }
    }
    cs_svc_fault_active = false;
    CHECK(close(ro_fd) == 0);
}

static struct gb_reactor *load_ring;
static struct gb_config_origin load_origin;
static char load_worker[PATH_MAX];
static uint64_t load_epoch = 100;

static void load_put_file(int dir, const char *name, const void *bytes, size_t n)
{
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && write(fd, bytes, n) == (ssize_t)n && !close(fd));
}

static struct gb_config_load *load_start(uint32_t limit, uint64_t deadline)
{
    struct gb_config_load *l = nullptr;
    struct gb_config_load_spec spec = {&load_origin, load_worker, 16u << 20, limit};
    CHECK(!gb_config_load_start(&l, load_ring, ++load_epoch, &spec, deadline));
    return l;
}

static void load_pump(struct gb_config_load *l, uint64_t end)
{
    int work = gb_config_load_progress(l);
    CHECK(work >= 0 && test_now() < end);
    uint64_t due = gb_config_load_deadline(l);
    if (due > end)
        due = end;
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(load_ring, events, 32, work || gb_config_load_closed(l) ? 0 : due,
                           &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(events + i));
}

static struct gb_configuration_result load_collect(struct gb_config_load **handle)
{
    uint64_t end = test_deadline();
    struct gb_config_load *l = *handle;
    while (!gb_config_load_closed(l))
        load_pump(l, end);
    struct gb_configuration_result result;
    CHECK(gb_config_load_take(l, &result) == 1 && !gb_config_load_take(l, &result));
    CHECK(!gb_config_load_destroy(handle) && !*handle);
    return result;
}

static int load_independent(void *owner, const struct gb_io_event *e)
{
    struct gb_event_sink *sink = owner;
    CHECK(e->owner == 7 && !e->result && sink->accept == load_independent);
    sink->accept = nullptr;
    return gb_reactor_retire(load_ring, e->owner, e->ticket);
}

static void test_config_load(void)
{
    static const char valid[] = "schema 1\n"
                                "view v type=text text=live\n"
                                "output view=v\n";
    gb_test_build_path(load_worker, sizeof(load_worker), "libexec/gaybar-configure");
    unsigned before = open_descriptor_count();
    char dir[] = "/tmp/gaybar-config-origin-XXXXXX";
    CHECK(mkdtemp(dir));
    char path[256], moved[256];
    CHECK(snprintf(path, sizeof(path), "%s/bar", dir) > 0 &&
          snprintf(moved, sizeof(moved), "%s-moved", dir) > 0 &&
          !gb_config_origin_open(&load_origin, path));
    load_put_file(load_origin.directory, load_origin.name, valid, sizeof(valid) - 1);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&load_ring, &config, &diagnostic));
    struct gb_config_load *l = load_start(sizeof(valid) - 1, test_deadline());
    struct gb_configuration_result held = load_collect(&l);
    CHECK(!held.error.error && held.declarations);
    l = load_start(sizeof(valid) - 2, test_deadline());
    CHECK(load_collect(&l).error.error == -EFBIG);
    CHECK(!rename(dir, moved) && !mkdir(dir, 0700));
    int other = open(dir, O_DIRECTORY | O_CLOEXEC);
    CHECK(other >= 0);
    load_put_file(other, "bar", "[different", 10);
    l = load_start(8192, test_deadline());
    struct gb_configuration_result same = load_collect(&l);
    CHECK(!same.error.error &&
          !memcmp(gb_declarations_source(same.declarations).data, valid, sizeof(valid) - 1));
    gb_declarations_destroy(&same.declarations);
    load_put_file(load_origin.directory, "new", "[bad", 4);
    CHECK(!renameat(load_origin.directory, "new", load_origin.directory, load_origin.name));
    l = load_start(8192, test_deadline());
    struct gb_configuration_result bad = load_collect(&l);
    CHECK(bad.error.error < 0 && bad.error.end <= 4 && *bad.error.message && !bad.declarations);
    CHECK(!unlinkat(load_origin.directory, load_origin.name, 0));
    l = load_start(8192, test_deadline());
    CHECK(load_collect(&l).error.error == -ENOENT);
    l = load_start(8192, test_deadline());
    gb_config_load_cancel(l);
    CHECK(gb_config_load_destroy(&l) == -EBUSY && load_collect(&l).error.error == -ECANCELED);
    CHECK(!mkfifoat(load_origin.directory, load_origin.name, 0600));
    int writer = openat(load_origin.directory, load_origin.name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    CHECK(writer >= 0 && write(writer, "schema=", 7) == 7);
    l = load_start(8192, test_now() + UINT64_C(800000000));
    struct gb_event_sink probe = {.accept = load_independent};
    gb_ticket ticket;
    CHECK(!gb_reactor_nop(load_ring, 7, &probe, &ticket));
    uint64_t end = test_deadline();
    int queued;
    do {
        uint64_t slice = test_now() + UINT64_C(10000000);
        int work = gb_config_load_progress(l);
        struct gb_io_event events[16];
        size_t count;
        CHECK(work >= 0 && !gb_reactor_poll(load_ring, events, 16, work ? 0 : slice, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(events + i));
        CHECK(test_now() < end && ioctl(writer, FIONREAD, &queued) == 0);
    } while (probe.accept || queued);
    CHECK(!gb_config_load_closed(l));
    CHECK(load_collect(&l).error.error == -ETIMEDOUT && !close(writer));
    CHECK(!unlinkat(load_origin.directory, load_origin.name, 0));
    CHECK(gb_declarations_view_count(held.declarations) == 1 &&
          gb_declarations_source(held.declarations).length == sizeof(valid) - 1);
    gb_declarations_destroy(&held.declarations);
    CHECK(!gb_reactor_destroy(&load_ring) && !unlinkat(other, "bar", 0) && !close(other));
    gb_config_origin_close(&load_origin);
    CHECK(!rmdir(dir) && !rmdir(moved) && open_descriptor_count() == before);
}

static struct gb_view_snapshot *layout_snapshot(struct gb_declarations *d, const char *view_name)
{
    uint32_t vid = UINT32_MAX;
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i) {
        struct gb_config_value v = {};
        CHECK(!gb_config_get(gb_declarations_input(d), gb_declarations_view(d, i)->source, &v));
        if (v.key.length == strlen(view_name) && !memcmp(v.key.data, view_name, v.key.length)) {
            vid = i;
            break;
        }
    }
    CHECK(vid != UINT32_MAX);
    struct gb_view_program *vp = nullptr;
    struct gb_view_state *vs = nullptr;
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    CHECK(!gb_view_program_create(&vp, d, 1 << 22, nullptr));
    CHECK(!gb_view_state_create(&vs, vp, vid, &epochs, 1 << 22));
    uint32_t nsrc = gb_view_program_sources(vp);
    struct gb_view_input *inputs = nsrc ? calloc(nsrc, sizeof(*inputs)) : nullptr;
    CHECK(!nsrc || inputs);
    CHECK(!gb_view_state_begin(vs, inputs, nsrc));
    while (gb_view_state_busy(vs))
        CHECK(gb_view_state_progress(vs, 4096) >= 0);
    struct gb_view_snapshot *snap = gb_view_state_snapshot(vs);
    CHECK(snap != nullptr);
    free(inputs);
    gb_view_state_destroy(&vs);
    gb_view_program_release(vp);
    return snap;
}

static uint32_t layout_member(const struct gb_declarations *d, uint32_t table, const char *name)
{
    uint32_t id = GB_SCHEMA_NONE;
    if (gb_config_find(gb_declarations_input(d), table,
                       (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &id))
        return GB_SCHEMA_NONE;
    return id;
}

static void test_layout_schema_and_style(void)
{
    static_assert(sizeof(struct gb_box_style) == 192);
    static_assert(sizeof(struct gb_box_ext) == 1088);

    /* 1. Schema compilation + GDC1 round-trip for first-class triband, fits, and when_flags. */
    {
        const char src[] =
            "schema 1\n"
            "provider p module=p.wasm\n"
            "theme firewall=tabular hysteresis=\"12px\" follower=#false follower_tau=\"45ms\" { "
            "tokens fw_hyst=hysteresis tau_sec=\"0.05s\" }\n"
            "view bar layout=triband {\n"
            "    style role=bar accessibility_id=top-bar label=\"Main Bar\" firewall=fixed "
            "hysteresis=8.5\n"
            "    row {\n"
            "        style role=group accessibility_id=start-band follower=#true "
            "follower_tau=\"${tau_sec}\"\n"
            "        text ws1 {\n"
            "            style role=button label=\"Workspace 1\" {\n"
            "                firewall inherit=#true\n"
            "                hysteresis px=16\n"
            "                follower inherit=#true\n"
            "                follower_tau ms=30\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    fits {\n"
            "        when field=ok negate=#true { source provider=p table=t row=0 }\n"
            "        style role=status label=Center firewall=\"${fw_hyst}\" hysteresis=-0.0 "
            "overflow=scroll {\n"
            "            follower initial=#true\n"
            "            follower_tau s=0.02\n"
            "        }\n"
            "        text \"Full Title\"\n"
            "        text Short\n"
            "    }\n"
            "    row {\n"
            "        style {\n"
            "            firewall unset=#true\n"
            "            hysteresis unset=#true\n"
            "            follower_tau unset=#true\n"
            "        }\n"
            "        text \"12:00\" { style role=label accessibility_id=clock firewall=tabular }\n"
            "        text btn { style role=button accessibility_id=\"\" label=\"\" }\n"
            "    }\n"
            "}\n"
            "output view=bar\n";

        struct gb_declarations *d = nullptr;
        struct gb_schema_error serr = {};
        CHECK(sc_compile(src, &d, &serr) == 0);
        sc_invariants(d);

        /* Verify first-class GB_VIEW_TRIBAND / GB_VIEW_FITS and when_flags independence. */
        uint32_t root = gb_declarations_view(d, 0)->root;
        CHECK(gb_declarations_node(d, root)->kind == GB_VIEW_TRIBAND);
        uint32_t c0 = 0, c1 = 0, c2 = 0;
        CHECK(!gb_declarations_child(d, root, 0, &c0) && !gb_declarations_child(d, root, 1, &c1) &&
              !gb_declarations_child(d, root, 2, &c2));
        CHECK(gb_declarations_node(d, c0)->kind == GB_VIEW_ROW);
        CHECK(gb_declarations_node(d, c1)->kind == GB_VIEW_FITS);
        CHECK(gb_declarations_node(d, c2)->kind == GB_VIEW_ROW);
        struct gb_decl_node_when nw = {};
        CHECK(gb_declarations_node_when(d, c1, &nw) == 1 && nw.negate == true);

        /* GDC1 prepared round-trip preserves GB_VIEW_TRIBAND/GB_VIEW_FITS + when_flags. */
        int pfd = -1;
        struct gb_schema_error perr = {};
        CHECK(gb_declarations_prepare_file(&pfd,
                                           (struct gb_bytes){(const uint8_t *)src, sizeof(src) - 1},
                                           1 << 22, &perr) == 0 &&
              pfd >= 0);
        struct gb_declarations *mapped = nullptr;
        CHECK(gb_declarations_map_trusted(&mapped, pfd, 1 << 22) == 0 && mapped != nullptr);
        CHECK(close(pfd) == 0);
        CHECK(gb_declarations_node(mapped, root)->kind == GB_VIEW_TRIBAND &&
              gb_declarations_node(mapped, c1)->kind == GB_VIEW_FITS);
        struct gb_decl_node_when nw_mapped = {};
        CHECK(gb_declarations_node_when(mapped, c1, &nw_mapped) == 1 && nw_mapped.negate == true);
        gb_declarations_destroy(&mapped);

        /* Cascade, provenance, inheritance/reset, and GSI4 transport verification. */
        uint32_t theme = layout_member(d, 0, "theme");
        CHECK(theme != GB_SCHEMA_NONE);
        struct gb_view_snapshot *vsnap = layout_snapshot(d, "bar");
        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        struct gb_style_error sterr = {};
        CHECK(!gb_style_engine_create(&seng, d, &theme, 1, 1 << 22));
        CHECK(!gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr));
        CHECK(!gb_box_tree_prepare(sheet, 1 << 22, &btree, &sterr));

        /* Root: first-class fields live directly on gb_box_style (ext_tag == 0, no 1088B ext!). */
        const struct gb_box_profile *p_root = gb_style_sheet_box(sheet, 0);
        CHECK(p_root->style.ext_tag == 0 && gb_box_ext_is_default(&p_root->ext) &&
              p_root->style.firewall == GB_BOX_FIREWALL_FIXED && p_root->style.hysteresis == 8.5 &&
              !(p_root->style.flags & GB_BOX_FOLLOWER) && p_root->style.follower_tau == 45.0 &&
              p_root->origins[GB_BOX_FIREWALL_FIELD].usage != GB_SCHEMA_NONE &&
              p_root->origins[GB_BOX_HYSTERESIS_FIELD].usage != GB_SCHEMA_NONE &&
              p_root->origins[GB_BOX_FOLLOWER_TAU_FIELD].usage != GB_SCHEMA_NONE);

        /* Start band (view 1): follower=true, follower_tau=0.05s -> 50.0ms, ext_tag == 0. */
        const struct gb_box_profile *p_start = gb_style_sheet_box(sheet, 1);
        CHECK(p_start->style.ext_tag == 0 && (p_start->style.flags & GB_BOX_FOLLOWER) &&
              p_start->style.follower_tau == 50.0 &&
              p_start->origins[GB_BOX_FOLLOWER_FIELD].usage != GB_SCHEMA_NONE &&
              p_start->origins[GB_BOX_FOLLOWER_TAU_FIELD].value != GB_SCHEMA_NONE);

        /* ws1 (view 2): inherits firewall (none default from start), follower=true, tau=30ms,
         * hyst=16. */
        const struct gb_box_profile *p_ws1 = gb_style_sheet_box(sheet, 2);
        CHECK(p_ws1->style.ext_tag == 0 && p_ws1->style.firewall == GB_BOX_FIREWALL_NONE &&
              p_ws1->style.hysteresis == 16.0 && (p_ws1->style.flags & GB_BOX_FOLLOWER) &&
              p_ws1->style.follower_tau == 30.0);

        /* Center fits (view 3): firewall=hysteresis via token, hysteresis=+0.0, tau=20ms. */
        const struct gb_box_profile *p_center = gb_style_sheet_box(sheet, 3);
        CHECK(p_center->style.ext_tag == 0 &&
              p_center->style.firewall == GB_BOX_FIREWALL_HYSTERESIS &&
              p_center->style.hysteresis == 0.0 && !signbit(p_center->style.hysteresis) &&
              !(p_center->style.flags & GB_BOX_FOLLOWER) && p_center->style.follower_tau == 20.0);

        /* End band (view 6): unset resets to default -> ext_tag == 0! */
        const struct gb_box_profile *p_end = gb_style_sheet_box(sheet, 6);
        CHECK(p_end->style.firewall == GB_BOX_FIREWALL_NONE && p_end->style.hysteresis == 0.0 &&
              !(p_end->style.flags & GB_BOX_FOLLOWER) && p_end->style.follower_tau == 0.0 &&
              gb_box_ext_is_default(&p_end->ext) && p_end->style.ext_tag == 0);

        /* Presentation + scroll + GSI4 transport + direct semantics parity. */
        struct gb_presentation_program *pprog = nullptr;
        struct gb_text_budget *tbudget = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_epoch_allocator pepochs;
        gb_epoch_init(&pepochs, 100);
        CHECK(!gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr));
        CHECK(!gb_text_budget_create(&tbudget, 1 << 20));
        CHECK(!gb_presentation_state_create(&pstate, pprog, &pepochs, tbudget, 64, 1 << 20));
        CHECK(!gb_presentation_set_scroll(pstate, 3, 4.0, 12.5));
        CHECK(!gb_presentation_begin(pstate, vsnap));
        int pr = 0;
        while ((pr = gb_presentation_progress(pstate, 1024)) == 0)
            ;
        CHECK(pr == 2);
        struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
        CHECK(psnap != nullptr);
        double sx = 0, sy = 0;
        CHECK(!gb_presentation_get_scroll(psnap, 3, &sx, &sy) && sx == 4.0 && sy == 12.5);

        /* Serialize through GSI4 image.c and verify first-class kinds + style + scroll arrive. */
        struct gb_scene_image_source src_img = gb_presentation_image_source(psnap);
        int sfd = -1;
        struct gb_scene_image_error ierr = {};
        CHECK(!gb_scene_image_prepare(&sfd, &src_img, 1, 1, 1 << 22, &ierr) && sfd >= 0);
        struct gb_scene_image *simg = nullptr;
        CHECK(!gb_scene_image_map(&simg, sfd, 1 << 22, &ierr) && simg != nullptr);
        CHECK(close(sfd) == 0);

        const struct gb_layout_input *lin = gb_scene_image_layout(simg);
        struct gb_layout_node lroot = {}, lstart = {}, lcenter = {};
        CHECK(!gb_layout_input_node(lin, 0, &lroot) && !gb_layout_input_node(lin, 1, &lstart) &&
              !gb_layout_input_node(lin, 3, &lcenter));
        CHECK(lroot.kind == GB_VIEW_TRIBAND && lroot.style->ext_tag == 0 &&
              lroot.style->firewall == GB_BOX_FIREWALL_FIXED && lroot.style->hysteresis == 8.5 &&
              lroot.style->follower_tau == 45.0);
        CHECK(lstart.kind == GB_VIEW_ROW && lstart.style->ext_tag == 0 &&
              (lstart.style->flags & GB_BOX_FOLLOWER) && lstart.style->follower_tau == 50.0);
        const struct gb_box_ext *ecenter = gb_box_style_ext(lcenter.style);
        CHECK(lcenter.kind == GB_VIEW_FITS && lcenter.style->ext_tag == GB_BOX_EXT_MAGIC &&
              lcenter.style->firewall == GB_BOX_FIREWALL_HYSTERESIS && ecenter->scroll[0] == 4.0 &&
              ecenter->scroll[1] == 12.5 && lcenter.style->follower_tau == 20.0);

        /* Direct semantics extraction parity vs GSI4 without building a memfd,
         * including empty-string "" -> {nullptr, 0} normalization parity. */
        uint64_t img_scount = gb_scene_image_semantic_count(simg);
        CHECK(img_scount == 6 && gb_presentation_semantic_count(psnap) == img_scount);
        uint64_t got = 99;
        CHECK(gb_presentation_snapshot_extract_semantics(nullptr, nullptr, 0, &got) == -EINVAL &&
              got == 0);
        CHECK(gb_presentation_snapshot_extract_semantics(psnap, nullptr, img_scount, &got) ==
                  -EINVAL &&
              got == img_scount);
        struct gb_semantic_node extracted[8] = {};
        CHECK(gb_presentation_snapshot_extract_semantics(psnap, extracted, img_scount - 1, &got) ==
                  -ENOSPC &&
              got == img_scount);
        CHECK(gb_presentation_snapshot_extract_semantics(psnap, extracted, 8, &got) == 0 &&
              got == img_scount);
        bool saw_empty_btn = false;
        for (uint64_t si = 0; si < img_scount; ++si) {
            struct gb_semantic_node expected = {};
            CHECK(!gb_scene_image_semantic_at(simg, si, &expected));
            CHECK(extracted[si].node == expected.node && extracted[si].role == expected.role &&
                  extracted[si].accessibility_id.length == expected.accessibility_id.length &&
                  (extracted[si].accessibility_id.data == nullptr) ==
                      (expected.accessibility_id.data == nullptr) &&
                  (!expected.accessibility_id.length ||
                   !memcmp(extracted[si].accessibility_id.data, expected.accessibility_id.data,
                           expected.accessibility_id.length)) &&
                  extracted[si].label.length == expected.label.length &&
                  (extracted[si].label.data == nullptr) == (expected.label.data == nullptr) &&
                  (!expected.label.length ||
                   !memcmp(extracted[si].label.data, expected.label.data, expected.label.length)));
            if (extracted[si].role == GB_ROLE_BUTTON &&
                extracted[si].accessibility_id.length == 0 && extracted[si].label.length == 0) {
                CHECK(extracted[si].accessibility_id.data == nullptr &&
                      extracted[si].label.data == nullptr);
                saw_empty_btn = true;
            }
        }
        CHECK(saw_empty_btn);

        gb_scene_image_release(simg);
        gb_presentation_snapshot_release(psnap);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbudget);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
        gb_view_snapshot_release(vsnap);
        gb_declarations_destroy(&d);
        gb_config_image_free(&sc_input);
    }

    /* 2. Schema rejections (triband > 3 bands, unknown layout, leaf options on triband/fits). */
    {
        const char *bad_schema[] = {"schema 1\n"
                                    "view a layout=triband {\n"
                                    "    text \"1\"\n"
                                    "    text \"2\"\n"
                                    "    text \"3\"\n"
                                    "    text \"4\"\n"
                                    "}\n"
                                    "output view=a\n",
                                    "schema 1\n"
                                    "view a layout=quadband { (array)children }\n"
                                    "output view=a\n",
                                    "schema 1\n"
                                    "view a layout=triband text=bad { (array)children }\n"
                                    "output view=a\n",
                                    "schema 1\n"
                                    "view a layout=fits provider=p { (array)children }\n"
                                    "output view=a\n"};
        for (size_t i = 0; i < sizeof(bad_schema) / sizeof(*bad_schema); ++i) {
            struct gb_declarations *d = nullptr;
            struct gb_schema_error err = {};
            int r = sc_compile(bad_schema[i], &d, &err);
            CHECK(r == -EINVAL && !d && err.error == -EINVAL && err.message[0]);
        }
        /* Valid triband with 0, 1, 2 bands and empty fits. */
        const char *ok_schema[] = {"schema 1\n"
                                   "view a layout=triband { (array)children }\n"
                                   "output view=a\n",
                                   "schema 1\n"
                                   "view a layout=triband { text c }\n"
                                   "output view=a\n",
                                   "schema 1\n"
                                   "view a layout=triband {\n"
                                   "    text l\n"
                                   "    text r\n"
                                   "}\n"
                                   "output view=a\n",
                                   "schema 1\n"
                                   "view a layout=fits { (array)children }\n"
                                   "output view=a\n"};
        for (size_t i = 0; i < sizeof(ok_schema) / sizeof(*ok_schema); ++i) {
            struct gb_declarations *d = nullptr;
            struct gb_schema_error err = {};
            CHECK(sc_compile(ok_schema[i], &d, &err) == 0 && d != nullptr);
            sc_invariants(d);
            gb_declarations_destroy(&d);
        }
        gb_config_image_free(&sc_input);
    }

    /* 3. Box style invalid values & :hover/:active visual-only rejection. */
    {
        const char *bad_styles[] = {"firewall=bogus",         "firewall=1",
                                    "firewall=#true",         "hysteresis=-1",
                                    "hysteresis=\"-4px\"",    "{ hysteresis px=-0.5 }",
                                    "hysteresis=\"50%\"",     "hysteresis=#nan",
                                    "hysteresis=#inf",        "hysteresis=#true",
                                    "follower=yes",           "follower=1",
                                    "follower_tau=0",         "follower_tau=-5",
                                    "follower_tau=\"0ms\"",   "follower_tau=\"-10ms\"",
                                    "follower_tau=\"0s\"",    "follower_tau=\"10px\"",
                                    "{ follower_tau ms=0 }",  "{ follower_tau s=-0.1 }",
                                    "{ follower_tau px=10 }", "follower_tau=#nan",
                                    "follower_tau=#inf",      "follower_tau=#true"};
        for (size_t i = 0; i < sizeof(bad_styles) / sizeof(*bad_styles); ++i) {
            char buf[256];
            CHECK(snprintf(buf, sizeof(buf),
                           "schema 1\n"
                           "view a type=text text=x { style %s }\n"
                           "output view=a\n",
                           bad_styles[i]) > 0);
            struct gb_declarations *d = nullptr;
            struct gb_schema_error serr = {};
            CHECK(sc_compile(buf, &d, &serr) == 0);
            struct gb_view_snapshot *vsnap = layout_snapshot(d, "a");
            struct gb_style_engine *seng = nullptr;
            struct gb_style_sheet *sheet = nullptr;
            struct gb_style_error sterr = {};
            CHECK(!gb_style_engine_create(&seng, d, nullptr, 0, 1 << 20));
            int r = gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr);
            CHECK((r == -EINVAL || r == -ERANGE) && !sheet && sterr.error == r &&
                  sterr.usage != GB_SCHEMA_NONE);
            gb_style_engine_destroy(&seng);
            gb_view_snapshot_release(vsnap);
            gb_declarations_destroy(&d);
        }

        const char *bad_states[] = {
            "{ hover firewall=fixed }",  "{ active firewall=tabular }",
            "{ hover hysteresis=8 }",    "{ active hysteresis=\"4px\" }",
            "{ hover follower=#true }",  "{ active follower=#false }",
            "{ hover follower_tau=45 }", "{ active follower_tau=\"30ms\" }"};
        for (size_t i = 0; i < sizeof(bad_states) / sizeof(*bad_states); ++i) {
            char buf[256];
            CHECK(snprintf(buf, sizeof(buf),
                           "schema 1\n"
                           "view a type=text text=x { style %s }\n"
                           "output view=a\n",
                           bad_states[i]) > 0);
            struct gb_declarations *d = nullptr;
            struct gb_schema_error serr = {};
            CHECK(sc_compile(buf, &d, &serr) == 0);
            struct gb_view_snapshot *vsnap = layout_snapshot(d, "a");
            struct gb_style_engine *seng = nullptr;
            struct gb_style_sheet *sheet = nullptr;
            struct gb_box_tree *btree = nullptr;
            struct gb_presentation_program *pprog = nullptr;
            struct gb_style_error sterr = {};
            CHECK(!gb_style_engine_create(&seng, d, nullptr, 0, 1 << 20));
            CHECK(!gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr));
            CHECK(!gb_box_tree_prepare(sheet, 1 << 20, &btree, &sterr));
            CHECK(gb_presentation_program_create(&pprog, btree, vsnap, 1 << 20, &sterr) ==
                      -ENOTSUP &&
                  !pprog && sterr.error == -ENOTSUP && sterr.usage != GB_SCHEMA_NONE);
            gb_box_tree_release(btree);
            gb_style_sheet_release(sheet);
            gb_style_engine_destroy(&seng);
            gb_view_snapshot_release(vsnap);
            gb_declarations_destroy(&d);
        }
        gb_config_image_free(&sc_input);
    }

    /* 4. Direct gb_box_ext_validate edge cases. */
    {
        struct gb_box_ext ext = {};
        CHECK(gb_box_ext_validate(nullptr) == -EINVAL && gb_box_ext_validate(&ext) == 0 &&
              gb_box_ext_is_default(&ext));
        ext.border[0] = -1.0;
        CHECK(gb_box_ext_validate(&ext) == -EINVAL);
        ext.border[0] = 2.0;
        ext.scroll[0] = (double)NAN;
        CHECK(gb_box_ext_validate(&ext) == -EINVAL);
        ext.scroll[0] = 4.0;
        ext.col_count = GB_GRID_MAX_TRACKS + 1;
        CHECK(gb_box_ext_validate(&ext) == -EINVAL);
        ext.col_count = 1;
        ext.cols[0].unit = 99;
        CHECK(gb_box_ext_validate(&ext) == -EINVAL);
        ext.cols[0].unit = GB_GRID_FR;
        ext.cols[0].value = 1.0;
        CHECK(gb_box_ext_validate(&ext) == 0 && !gb_box_ext_is_default(&ext));
    }

    /* 5. O(1) identity hash table lookup, pointer states, zero-semantics, & OOM fault unwind. */
    {
        char *src = nullptr;
        size_t len = 0;
        FILE *f = open_memstream(&src, &len);
        CHECK(f != nullptr);
        fputs("schema 1\n"
              "view wide layout=triband {\n"
              "row { style overflow=scroll\n",
              f);
        for (unsigned i = 0; i < 256; ++i)
            fprintf(f, "%stext n%u { style { hover background=\"#112233\" } }\n", i ? "" : "", i);
        fputs("}\n"
              "fits { text mid }; text end\n"
              "}\n"
              "output view=wide\n",
              f);
        CHECK(fclose(f) == 0);

        struct gb_declarations *d = nullptr;
        struct gb_schema_error serr = {};
        CHECK(sc_compile(src, &d, &serr) == 0);
        free(src);

        struct gb_view_snapshot *vsnap = layout_snapshot(d, "wide");
        struct gb_style_engine *seng = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        struct gb_box_tree *btree = nullptr;
        CHECK(!gb_style_engine_create(&seng, d, nullptr, 0, 1 << 24));
        CHECK(!gb_style_sheet_prepare(seng, vsnap, &sheet, nullptr));
        CHECK(!gb_box_tree_prepare(sheet, 1 << 24, &btree, nullptr));

        /* OOM fault injection across every malloc/realloc in gb_presentation_program_create. */
        size_t total_allocs = 0;
        cs_fail_only = true;
        cs_calls = 0;
        cs_fail_at = SIZE_MAX;
        struct gb_presentation_program *pprog = nullptr;
        CHECK(!gb_presentation_program_create(&pprog, btree, vsnap, 1 << 24, nullptr));
        total_allocs = cs_calls;
        size_t prog_bytes = gb_presentation_program_allocation(pprog);
        gb_presentation_program_release(pprog);
        CHECK(total_allocs > 5 && prog_bytes > 0);
        for (size_t fail_idx = 0; fail_idx < total_allocs; ++fail_idx) {
            cs_calls = 0;
            cs_fail_at = fail_idx;
            struct gb_presentation_program *bad = nullptr;
            struct gb_style_error perr = {};
            int r = gb_presentation_program_create(&bad, btree, vsnap, 1 << 24, &perr);
            CHECK(r == -ENOMEM && !bad && perr.error == -ENOMEM);
        }
        cs_fail_only = false;
        cs_fail_at = SIZE_MAX;

        /* Tight budget (-ENOSPC) rollback check. */
        struct gb_presentation_program *tight = nullptr;
        CHECK(gb_presentation_program_create(&tight, btree, vsnap, prog_bytes / 2, nullptr) ==
                  -ENOSPC &&
              !tight);

        /* Normal create + verify O(1) lookup across all 261 nodes + hover transitions. */
        pprog = nullptr;
        struct gb_text_budget *tbudget = nullptr;
        struct gb_presentation_state *pstate = nullptr;
        struct gb_epoch_allocator pepochs;
        gb_epoch_init(&pepochs, 500);
        CHECK(!gb_presentation_program_create(&pprog, btree, vsnap, 1 << 24, nullptr));
        CHECK(!gb_text_budget_create(&tbudget, 1 << 20));
        CHECK(!gb_presentation_state_create(&pstate, pprog, &pepochs, tbudget, 64, 1 << 22));
        CHECK(!gb_presentation_begin(pstate, vsnap));
        int pr = 0;
        while ((pr = gb_presentation_progress(pstate, 4096)) == 0)
            ;
        CHECK(pr == 2);
        struct gb_presentation_snapshot *psnap = gb_presentation_capture(pstate);
        CHECK(psnap != nullptr);

        /* Zero semantics case returns 0 cleanly even with out == nullptr and capacity == 0. */
        uint64_t scount = 77;
        CHECK(gb_presentation_semantic_count(psnap) == 0 &&
              gb_presentation_snapshot_extract_semantics(psnap, nullptr, 0, &scount) == 0 &&
              scount == 0);

        const struct gb_view_topology *topo = gb_view_snapshot_topology(vsnap);
        const struct gb_view_node *vnodes = gb_view_topology_nodes(topo);
        uint64_t nviews = gb_view_topology_count(topo);
        CHECK(nviews >= 260);
        for (uint64_t i = 0; i < nviews; ++i)
            CHECK(gb_presentation_find_view(psnap, vnodes[i].identity) == i);
        CHECK(gb_presentation_find_view(psnap, 0) == UINT64_MAX &&
              gb_presentation_find_view(psnap, UINT64_C(0xdeadbeefcafebabe)) == UINT64_MAX &&
              gb_presentation_find_view(nullptr, vnodes[0].identity) == UINT64_MAX);

        /* Exercise pointer hover transitions via the hash table across first/middle/last leaves. */
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[2].identity, 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[2].identity, 0) == 0);
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[130].identity, 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, vnodes[257].identity, 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, UINT64_C(0x999999), 0) == 1);
        CHECK(gb_presentation_set_pointer_state(pstate, 0, 0) == 0);

        gb_presentation_snapshot_release(psnap);
        gb_presentation_state_destroy(&pstate);
        gb_text_budget_release(tbudget);
        gb_presentation_program_release(pprog);
        gb_box_tree_release(btree);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&seng);
        gb_view_snapshot_release(vsnap);
        gb_declarations_destroy(&d);
        gb_config_image_free(&sc_input);
    }

    /* 6. Runtime triband > 3 physical children (via stripped repeat) rejected with -EINVAL. */
    {
        const char repeat_triband[] = "schema 1\n"
                                      "provider p module=p.wasm\n"
                                      "view bar layout=triband {\n"
                                      "    repeat {\n"
                                      "        source provider=p table=bands\n"
                                      "        text {\n"
                                      "            source provider=p table=bands row=current\n"
                                      "            parts { - column=name }\n"
                                      "        }\n"
                                      "    }\n"
                                      "}\n"
                                      "output view=bar\n";
        struct gb_declarations *d = nullptr;
        struct gb_schema_error serr = {};
        CHECK(sc_compile(repeat_triband, &d, &serr) == 0);
        sc_invariants(d);

        for (uint32_t nrows = 3; nrows <= 4; ++nrows) {
            const struct gb_column_spec spec = {GB_BYTES_LITERAL("name"), {}, GB_VALUE_TEXT, false};
            uint32_t mlen = 0;
            CHECK(!gb_model_size(&spec, 1, nrows, nrows, &mlen));
            uint8_t *mbuf = malloc(mlen);
            CHECK(mbuf != nullptr);
            struct gb_model_writer mw;
            struct gb_write_column mf;
            CHECK(!gb_model_write_begin(&mw, mbuf, mlen, &spec, &mf, 1, nrows, nrows, 1, nrows));
            for (uint32_t row = 0; row < nrows; ++row) {
                uint8_t ch = (uint8_t)('a' + row);
                CHECK(!gb_model_write_id(&mw, row, row + 1));
                CHECK(!gb_model_write_text(&mw, row, 0, (struct gb_bytes){&ch, 1}));
            }
            struct gb_model *model = nullptr;
            struct gb_model_error merr = {};
            CHECK(!gb_model_prepare(&model, mbuf, mlen, &merr));
            free(mbuf);

            struct gb_view_program *vp = nullptr;
            struct gb_view_state *vs = nullptr;
            struct gb_epoch_allocator epochs;
            gb_epoch_init(&epochs, 1);
            CHECK(!gb_view_program_create(&vp, d, 1 << 22, nullptr));
            CHECK(!gb_view_state_create(&vs, vp, 0, &epochs, 1 << 22));
            struct gb_view_input vin = {.model = model, .owner = 1};
            CHECK(!gb_view_state_begin(vs, &vin, 1));
            while (gb_view_state_busy(vs))
                CHECK(gb_view_state_progress(vs, 4096) >= 0);
            struct gb_view_snapshot *vsnap = gb_view_state_snapshot(vs);
            CHECK(vsnap != nullptr);

            struct gb_style_engine *seng = nullptr;
            struct gb_style_sheet *sheet = nullptr;
            struct gb_box_tree *btree = nullptr;
            struct gb_presentation_program *pprog = nullptr;
            struct gb_style_error sterr = {};
            CHECK(!gb_style_engine_create(&seng, d, nullptr, 0, 1 << 22));
            CHECK(!gb_style_sheet_prepare(seng, vsnap, &sheet, &sterr));
            CHECK(!gb_box_tree_prepare(sheet, 1 << 22, &btree, &sterr));
            int pr = gb_presentation_program_create(&pprog, btree, vsnap, 1 << 22, &sterr);
            if (nrows == 3) {
                CHECK(pr == 0 && pprog != nullptr);
                gb_presentation_program_release(pprog);
            } else {
                CHECK(pr == -EINVAL && !pprog && sterr.error == -EINVAL &&
                      sterr.usage != GB_SCHEMA_NONE);
            }

            gb_box_tree_release(btree);
            gb_style_sheet_release(sheet);
            gb_style_engine_destroy(&seng);
            gb_view_snapshot_release(vsnap);
            gb_view_state_destroy(&vs);
            gb_view_program_release(vp);
            gb_model_release(model);
        }
        gb_declarations_destroy(&d);
        gb_config_image_free(&sc_input);
    }
}

static void test_wallpaper_plan(void)
{
    const char *kdl = "schema 1\nwallpaper device=discrete {\n"
                      " output \"HDMI-A-1\" interval=\"0s\" gamemode=#false shuffle=#true {\n"
                      "  image \"A.png\" fit=fill crop=entropy\n"
                      "  image \"A.png\" fit=fit\n"
                      "  transition duration=\"2.4s\" style=regular appearance=dark motion=lens "
                      "tint=\"#ff003380\" tint_amount=0.625\n"
                      " }\n}\n";
    struct gb_declarations *d = ac_compile(kdl);
    struct gb_bytes plan = gb_declarations_wallpaper(d), cursor = plan;
    struct gb_wall_header h;
    struct gb_wall_output o;
    struct gb_wall_image image;
    CHECK(gb_wall_valid(plan) && gb_wall_take(&cursor, &h, sizeof(h)) && h.outputs == 1);
    CHECK(!strcmp(gb_wall_string(&cursor, h.device_bytes), "discrete"));
    CHECK(gb_wall_take(&cursor, &o, sizeof(o)) && o.images == 2 && o.interval_ns == 0 &&
          o.duration_ns == 2400000000 && o.tint_amount == 0.625f && o.style == 1 &&
          o.appearance == 2 && o.motion == 1 &&
          o.flags == (GB_WALL_TRANSITION | GB_WALL_SHUFFLE | GB_WALL_TINT) && o.tint[3] == 128);
    CHECK(!strcmp(gb_wall_string(&cursor, o.name_bytes), "HDMI-A-1"));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_wall_take(&cursor, &image, sizeof(image)) && image.fit == i &&
              image.crop == (i ? 0 : 2) &&
              !strcmp(gb_wall_string(&cursor, image.path_bytes), "A.png"));
    }
    uint8_t damaged[512];
    CHECK(plan.length <= sizeof(damaged));
    memcpy(damaged, plan.data, plan.length);
    float bad = NAN;
    memcpy(damaged + sizeof(h) + h.device_bytes + offsetof(struct gb_wall_output, tint_amount),
           &bad, sizeof(bad));
    CHECK(!gb_wall_valid((struct gb_bytes){damaged, plan.length}));
    CHECK(!cursor.length);
    for (uint32_t n = 0; n < plan.length; ++n)
        CHECK(!gb_wall_valid((struct gb_bytes){plan.data, n}));
    gb_declarations_destroy(&d);
}
int main(void)
{
    test_kdl();
    test_globs();
    test_schema();
    test_schema_faults();
    test_provider_and_stream_plans();
    test_action_configuration();
    test_configuration_wire_and_selection();
    test_configuration_export_faults();
    test_wallpaper_plan();
    test_configuration_prepared();
    test_configuration_prepared_faults();
    test_configuration_service_live();
    test_configuration_service_faults();
    test_config_load();
    test_layout_schema_and_style();
    puts("config_schema_suite: KDL, globs, schema cascade/plans/actions, GBC1/GDC1, "
         "configuration service/loader & layout schema/style/presentation passed");
    return 0;
}
