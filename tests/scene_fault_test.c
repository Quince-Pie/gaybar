#include "config/prepared.h"
#include "image/directory.h"
#include "image/pixels.h"
#include "model/image.h"
#include "module/model_writer.h"
#include "paint_fixture.h"
#include "render/api.h"
#include "render/arena.h"
#include "render/arena_plan.h"
#include "scene/box_style.h"
#include "scene/box_tree.h"
#include "scene/cascade.h"
#include "scene/geometry.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "scene/styles.h"
#include "scene/typography.h"
#include "scene/view.h"
#include "scene_image_fixture.h"
#include "scene_pixel_fixture.h"
#include "style_fixture.h"
#include "support.h"
#include "worker/wire.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- Unified linker-wrap fault & allocation tracker (0 .c includes) ------ */
void *__real_malloc(size_t bytes);
void *__real_calloc(size_t count, size_t width);
void *__real_realloc(void *old, size_t bytes);
void __real_free(void *p);
void __real_free_sized(void *p, size_t bytes);
int __real_memfd_create(const char *name, unsigned flags);
int __real_ftruncate(int fd, off_t length);
void *__real_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t size);
int __real_fcntl(int fd, int cmd, ...);
int __real_fstat(int fd, struct stat *st);
ssize_t __real_pread(int fd, void *buf, size_t count, off_t offset);
ssize_t __real_pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset);
int __real_fallocate(int fd, int mode, off_t offset, off_t len);
int __real_close(int fd);
locale_t __real_newlocale(int category_mask, const char *locale, locale_t base);
void __real_freelocale(locale_t locobj);

void *__wrap_malloc(size_t bytes);
void *__wrap_calloc(size_t count, size_t width);
void *__wrap_realloc(void *old, size_t bytes);
void __wrap_free(void *p);
void __wrap_free_sized(void *p, size_t bytes);
int __wrap_memfd_create(const char *name, unsigned flags);
int __wrap_ftruncate(int fd, off_t length);
void *__wrap_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __wrap_munmap(void *address, size_t size);
int __wrap_fcntl(int fd, int cmd, ...);
int __wrap_fstat(int fd, struct stat *st);
ssize_t __wrap_pread(int fd, void *buf, size_t count, off_t offset);
ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset);
int __wrap_fallocate(int fd, int mode, off_t offset, off_t len);
int __wrap_close(int fd);
locale_t __wrap_newlocale(int category_mask, const char *locale, locale_t base);
void __wrap_freelocale(locale_t locobj);

enum fault_op {
    F_NONE = 0,
    F_COUNTED_ANY,
    F_ALLOC,
    F_ALLOC_AND_MUNMAP,
    F_LOCALE,
    F_MEMFD,
    F_TRUNCATE,
    F_MMAP_ANY,
    F_MMAP_WRITE,
    F_MMAP_READ,
    F_MUNMAP,
    F_FCNTL_ADD_SEALS,
    F_FCNTL_GET_SEALS,
    F_FCNTL_DUPFD,
    F_FSTAT,
    F_PREAD_SHORT,
    F_PWRITEV_FAIL,
    F_PWRITEV_ZERO,
    F_PWRITEV_PARTIAL_ERR,
    F_FALLOCATE,
    F_CLOSE_AFTER
};

struct alloc_entry {
    void *ptr;
    size_t bytes;
};

enum { MAX_TRACKED_ALLOCS = 8192 };
static _Thread_local bool in_wrap;
static bool track_enabled;
static bool fault_armed;
static enum fault_op fault_kind;
static int fault_errno = ENOMEM;
static size_t fault_at = SIZE_MAX;
static size_t wrap_calls;
static size_t locale_calls, locale_live;
static size_t live_allocs, retained_bytes, peak_bytes;
static size_t live_maps, live_memfds;
static struct alloc_entry tracked[MAX_TRACKED_ALLOCS];

static unsigned writev_calls, writev_short_limit;
static size_t writev_cursor;
static bool writev_eintr_first;

static void tracker_reset(void)
{
    fault_armed = false;
    fault_kind = F_NONE;
    fault_errno = ENOMEM;
    fault_at = SIZE_MAX;
    wrap_calls = 0;
    locale_calls = 0;
    locale_live = 0;
    live_allocs = 0;
    retained_bytes = 0;
    peak_bytes = 0;
    live_maps = 0;
    live_memfds = 0;
    writev_calls = 0;
    writev_short_limit = 0;
    writev_cursor = 0;
    writev_eintr_first = false;
}

static void arm_counted(size_t at)
{
    wrap_calls = 0;
    fault_kind = F_COUNTED_ANY;
    fault_errno = ENOMEM;
    fault_at = at;
    fault_armed = true;
}

static void arm_op(enum fault_op kind, int err)
{
    wrap_calls = 0;
    fault_kind = kind;
    fault_errno = err;
    fault_at = 0;
    fault_armed = true;
}

static void disarm_fault(void)
{
    fault_armed = false;
    fault_kind = F_NONE;
    fault_at = SIZE_MAX;
}

static bool should_fail(enum fault_op op, bool counted)
{
    if (!fault_armed)
        return false;
    if (fault_kind == F_COUNTED_ANY) {
        if (!counted)
            return false;
        if (wrap_calls++ == fault_at) {
            errno = fault_errno;
            return true;
        }
        return false;
    }
    if (fault_kind != op)
        return false;
    if (wrap_calls++ == fault_at) {
        fault_kind = F_NONE;
        fault_armed = false;
        errno = fault_errno;
        return true;
    }
    return false;
}

static ssize_t find_tracked(void *p)
{
    for (size_t i = 0; i < live_allocs; ++i)
        if (tracked[i].ptr == p)
            return (ssize_t)i;
    return -1;
}

static void record_alloc(void *p, size_t bytes)
{
    if (!track_enabled || !p)
        return;
    CHECK(live_allocs < MAX_TRACKED_ALLOCS);
    tracked[live_allocs++] = (struct alloc_entry){p, bytes};
    retained_bytes += bytes;
    if (retained_bytes > peak_bytes)
        peak_bytes = retained_bytes;
}

void *__wrap_malloc(size_t bytes)
{
    if (in_wrap)
        return __real_malloc(bytes);
    in_wrap = true;
    if (fault_armed && fault_kind == F_ALLOC_AND_MUNMAP) {
        fault_kind = F_MUNMAP;
        fault_errno = EINVAL;
        wrap_calls = 0;
        fault_at = 0;
        errno = ENOMEM;
        in_wrap = false;
        return nullptr;
    }
    if (should_fail(F_ALLOC, true)) {
        in_wrap = false;
        return nullptr;
    }
    void *p = __real_malloc(bytes);
    record_alloc(p, bytes);
    in_wrap = false;
    return p;
}

void *__wrap_calloc(size_t count, size_t width)
{
    if (in_wrap)
        return __real_calloc(count, width);
    in_wrap = true;
    size_t bytes = 0;
    if (ckd_mul(&bytes, count, width)) {
        in_wrap = false;
        return nullptr;
    }
    if (fault_armed && fault_kind == F_ALLOC_AND_MUNMAP) {
        fault_kind = F_MUNMAP;
        fault_errno = EINVAL;
        wrap_calls = 0;
        fault_at = 0;
        errno = ENOMEM;
        in_wrap = false;
        return nullptr;
    }
    if (should_fail(F_ALLOC, true)) {
        in_wrap = false;
        return nullptr;
    }
    void *p = __real_calloc(count, width);
    record_alloc(p, bytes);
    in_wrap = false;
    return p;
}

void *__wrap_realloc(void *old, size_t bytes)
{
    if (in_wrap)
        return __real_realloc(old, bytes);
    if (!old)
        return __wrap_malloc(bytes);
    in_wrap = true;
    ssize_t idx = track_enabled ? find_tracked(old) : -1;
    if (should_fail(F_ALLOC, true)) {
        in_wrap = false;
        return nullptr;
    }
    void *p = __real_realloc(old, bytes);
    if (p && idx >= 0) {
        retained_bytes += bytes - tracked[idx].bytes;
        tracked[idx] = (struct alloc_entry){p, bytes};
        if (retained_bytes > peak_bytes)
            peak_bytes = retained_bytes;
    }
    in_wrap = false;
    return p;
}

void __wrap_free(void *p)
{
    if (in_wrap || !p) {
        __real_free(p);
        return;
    }
    in_wrap = true;
    if (track_enabled) {
        ssize_t idx = find_tracked(p);
        if (idx >= 0) {
            retained_bytes -= tracked[idx].bytes;
            tracked[idx] = tracked[--live_allocs];
        }
    }
    __real_free(p);
    in_wrap = false;
}

void __wrap_free_sized(void *p, size_t bytes)
{
    if (in_wrap || !p) {
        __real_free_sized(p, bytes);
        return;
    }
    in_wrap = true;
    if (track_enabled) {
        ssize_t idx = find_tracked(p);
        if (idx >= 0) {
            CHECK(tracked[idx].bytes == bytes);
            retained_bytes -= bytes;
            tracked[idx] = tracked[--live_allocs];
        }
    }
    __real_free_sized(p, bytes);
    in_wrap = false;
}

locale_t __wrap_newlocale(int category_mask, const char *locale, locale_t base)
{
    if (in_wrap)
        return __real_newlocale(category_mask, locale, base);
    in_wrap = true;
    if (track_enabled)
        ++locale_calls;
    if (should_fail(F_LOCALE, false)) {
        in_wrap = false;
        return (locale_t)0;
    }
    locale_t loc = __real_newlocale(category_mask, locale, base);
    if (track_enabled && loc)
        ++locale_live;
    in_wrap = false;
    return loc;
}

void __wrap_freelocale(locale_t locobj)
{
    if (in_wrap) {
        __real_freelocale(locobj);
        return;
    }
    in_wrap = true;
    if (track_enabled) {
        CHECK(locale_live > 0);
        --locale_live;
    }
    __real_freelocale(locobj);
    in_wrap = false;
}

int __wrap_memfd_create(const char *name, unsigned flags)
{
    if (in_wrap)
        return __real_memfd_create(name, flags);
    in_wrap = true;
    if (should_fail(F_MEMFD, fault_kind == F_COUNTED_ANY)) {
        in_wrap = false;
        return -1;
    }
    int fd = __real_memfd_create(name, flags);
    if (track_enabled && fd >= 0)
        ++live_memfds;
    in_wrap = false;
    return fd;
}

int __wrap_ftruncate(int fd, off_t length)
{
    if (in_wrap)
        return __real_ftruncate(fd, length);
    in_wrap = true;
    if (should_fail(F_TRUNCATE, fault_kind == F_COUNTED_ANY)) {
        in_wrap = false;
        return -1;
    }
    int r = __real_ftruncate(fd, length);
    in_wrap = false;
    return r;
}

void *__wrap_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset)
{
    if (in_wrap)
        return __real_mmap(address, size, prot, flags, fd, offset);
    in_wrap = true;
    enum fault_op specific = (prot & PROT_WRITE) ? F_MMAP_WRITE : F_MMAP_READ;
    if (should_fail(F_MMAP_ANY, fault_kind == F_COUNTED_ANY) || should_fail(specific, false)) {
        in_wrap = false;
        return MAP_FAILED;
    }
    void *p = __real_mmap(address, size, prot, flags, fd, offset);
    if (track_enabled && p != MAP_FAILED)
        ++live_maps;
    in_wrap = false;
    return p;
}

int __wrap_munmap(void *address, size_t size)
{
    if (in_wrap)
        return __real_munmap(address, size);
    in_wrap = true;
    if (should_fail(F_MUNMAP, false)) {
        in_wrap = false;
        return -1;
    }
    int r = __real_munmap(address, size);
    if (track_enabled && r == 0 && live_maps > 0)
        --live_maps;
    in_wrap = false;
    return r;
}

int __wrap_fcntl(int fd, int cmd, ...)
{
    int arg = 0;
    bool has_arg = (cmd == F_ADD_SEALS || cmd == F_DUPFD_CLOEXEC || cmd == F_DUPFD ||
                    cmd == F_SETFD || cmd == F_SETFL);
    if (has_arg) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, int);
        va_end(ap);
    }
    if (in_wrap)
        return has_arg ? __real_fcntl(fd, cmd, arg) : __real_fcntl(fd, cmd);
    in_wrap = true;
    if (cmd == F_GET_SEALS && (should_fail(F_FCNTL_GET_SEALS, fault_kind == F_COUNTED_ANY))) {
        in_wrap = false;
        return -1;
    }
    if (cmd == F_ADD_SEALS && (should_fail(F_FCNTL_ADD_SEALS, fault_kind == F_COUNTED_ANY))) {
        in_wrap = false;
        return -1;
    }
    if (cmd == F_DUPFD_CLOEXEC && should_fail(F_FCNTL_DUPFD, false)) {
        in_wrap = false;
        return -1;
    }
    int r = has_arg ? __real_fcntl(fd, cmd, arg) : __real_fcntl(fd, cmd);
    if (track_enabled && cmd == F_DUPFD_CLOEXEC && r >= 0)
        ++live_memfds;
    in_wrap = false;
    return r;
}

int __wrap_fstat(int fd, struct stat *st)
{
    if (in_wrap)
        return __real_fstat(fd, st);
    in_wrap = true;
    if (should_fail(F_FSTAT, fault_kind == F_COUNTED_ANY)) {
        in_wrap = false;
        return -1;
    }
    int r = __real_fstat(fd, st);
    in_wrap = false;
    return r;
}

ssize_t __wrap_pread(int fd, void *buf, size_t count, off_t offset)
{
    if (in_wrap)
        return __real_pread(fd, buf, count, offset);
    in_wrap = true;
    if (fault_armed && fault_kind == F_PREAD_SHORT && count > 0) {
        fault_kind = F_NONE;
        fault_armed = false;
        --count;
    }
    ssize_t r = __real_pread(fd, buf, count, offset);
    in_wrap = false;
    return r;
}

ssize_t __wrap_pwritev(int fd, const struct iovec *vectors, int count, off_t offset)
{
    if (in_wrap)
        return __real_pwritev(fd, vectors, count, offset);
    in_wrap = true;
    if (track_enabled) {
        CHECK(count >= 1 && count <= 2 && offset >= 0 && (size_t)offset == writev_cursor);
        ++writev_calls;
        if (fault_armed && (fault_kind == F_PWRITEV_FAIL ||
                            (fault_kind == F_PWRITEV_PARTIAL_ERR && writev_calls > 1))) {
            fault_kind = F_NONE;
            fault_armed = false;
            errno = fault_errno;
            in_wrap = false;
            return -1;
        }
        if (fault_armed && fault_kind == F_PWRITEV_ZERO) {
            fault_kind = F_NONE;
            fault_armed = false;
            in_wrap = false;
            return 0;
        }
        if (writev_eintr_first && writev_calls == 1) {
            errno = EINTR;
            in_wrap = false;
            return -1;
        }
        struct iovec limited[2];
        size_t remaining = (fault_armed && fault_kind == F_PWRITEV_PARTIAL_ERR) ? 1
                           : writev_short_limit                                 ? writev_short_limit
                                                                                : SIZE_MAX;
        int used = 0;
        while (used < count && remaining) {
            limited[used] = vectors[used];
            if (limited[used].iov_len > remaining)
                limited[used].iov_len = remaining;
            remaining -= limited[used].iov_len;
            ++used;
        }
        ssize_t n = __real_pwritev(fd, limited, used, offset);
        if (n > 0)
            writev_cursor += (size_t)n;
        in_wrap = false;
        return n;
    }
    ssize_t n = __real_pwritev(fd, vectors, count, offset);
    in_wrap = false;
    return n;
}

int __wrap_fallocate(int fd, int mode, off_t offset, off_t len)
{
    if (in_wrap)
        return __real_fallocate(fd, mode, offset, len);
    in_wrap = true;
    if (should_fail(F_FALLOCATE, false)) {
        in_wrap = false;
        return -1;
    }
    int r = __real_fallocate(fd, mode, offset, len);
    in_wrap = false;
    return r;
}

int __wrap_close(int fd)
{
    if (in_wrap)
        return __real_close(fd);
    in_wrap = true;
    int r = __real_close(fd);
    if (track_enabled && r == 0 && live_memfds > 0)
        --live_memfds;
    if (should_fail(F_CLOSE_AFTER, false)) {
        CHECK(r == 0);
        in_wrap = false;
        return -1;
    }
    in_wrap = false;
    return r;
}

static unsigned open_fd_count(void)
{
    in_wrap = true;
    DIR *d = opendir("/proc/self/fd");
    CHECK(d != nullptr);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    CHECK(closedir(d) == 0);
    in_wrap = false;
    return n;
}

/* ---- 1. box_fault_test --------------------------------------------------- */
static int bf_property(const void *context, uint32_t ordinal, struct gb_style_value *out,
                       struct gb_style_error *error)
{
    (void)error;
    const struct gb_bytes *text = context;
    *out = (struct gb_style_value){
        .value = {.key = ordinal ? GB_BYTES_LITERAL("height") : GB_BYTES_LITERAL("width"),
                  .text = *text,
                  .kind = GB_CONFIG_STRING},
        .usage = ordinal + 1,
        .resolved = ordinal + 3};
    return 0;
}
static int bf_get(const void *context, uint32_t handle, struct gb_style_value *out,
                  struct gb_style_error *error)
{
    (void)context;
    (void)handle;
    (void)out;
    (void)error;
    return -EINVAL;
}
static void test_box_fault(void)
{
    track_enabled = false;
    tracker_reset();
    enum { ZEROES = 100000 };
    size_t length = ZEROES + 3;
    uint8_t *long_text = __real_malloc(length);
    CHECK(long_text != nullptr);
    long_text[0] = '1';
    long_text[1] = '.';
    memset(long_text + 2, '0', ZEROES);
    long_text[length - 1] = '%';
    struct gb_bytes text = {long_text, (uint32_t)length};
    struct gb_style_reader reader = {
        .context = &text, .properties = 2, .property = bf_property, .get = bf_get};
    struct gb_box_profile result, before;
    struct gb_style_error error;
    memset(&result, 0x5a, sizeof(result));
    memcpy(&before, &result, sizeof(result));

    track_enabled = true;
    arm_counted(SIZE_MAX);
    CHECK(gb_box_prepare(&result, &reader, nullptr, length - 1, &error) == -ENOSPC && !wrap_calls &&
          !locale_calls && !memcmp(&result, &before, sizeof(result)));
    arm_op(F_ALLOC, ENOMEM);
    CHECK(gb_box_prepare(&result, &reader, nullptr, length, &error) == -ENOMEM && wrap_calls == 1 &&
          !locale_calls && !live_allocs && !memcmp(&result, &before, sizeof(result)));
    locale_calls = 0;
    arm_op(F_LOCALE, ENOMEM);
    CHECK(gb_box_prepare(&result, &reader, nullptr, length, &error) == -ENOMEM &&
          locale_calls == 1 && !live_allocs && !locale_live &&
          !memcmp(&result, &before, sizeof(result)));

    locale_calls = 0;
    peak_bytes = 0;
    arm_counted(SIZE_MAX);
    locale_t old_locale = uselocale((locale_t)0);
    CHECK(gb_box_prepare(&result, &reader, nullptr, length, &error) == 0 && wrap_calls == 2 &&
          locale_calls == 1 && !live_allocs && !locale_live && peak_bytes == length &&
          uselocale((locale_t)0) == old_locale);
    CHECK(gb_box_length_get(&result.style, GB_BOX_WIDTH).value == 1 &&
          gb_box_length_get(&result.style, GB_BOX_HEIGHT).unit == GB_BOX_PERCENT);
    disarm_fault();
    track_enabled = false;
    __real_free_sized(long_text, length);

    const char *values[] = {"1.25e+2%", "+.5%", "0e-99999%", "4.9406564584124654e-324%"};
    const double expected[] = {125, 0.5, 0, 0x0.0000000000001p-1022};
    track_enabled = true;
    for (unsigned i = 0; i < 4; ++i) {
        text = (struct gb_bytes){(const uint8_t *)values[i], (uint32_t)strlen(values[i])};
        locale_calls = 0;
        arm_counted(SIZE_MAX);
        CHECK(gb_box_prepare(&result, &reader, nullptr, 0, &error) == 0 && !wrap_calls &&
              locale_calls == 1 && !live_allocs && !locale_live &&
              gb_box_length_get(&result.style, GB_BOX_WIDTH).value == expected[i]);
    }
    disarm_fault();
    track_enabled = false;
    puts("box parsing faults: unbounded-length percentages, stack/heap storage, exact quota, "
         "allocation/locale failure cleanup and subnormal values passed");
}

/* ---- 2. box_tree_fault_test ---------------------------------------------- */
static void test_box_tree_fault(void)
{
    track_enabled = false;
    tracker_reset();
    char *text = nullptr;
    size_t length = 0;
    FILE *f = open_memstream(&text, &length);
    CHECK(f != nullptr);
    fputs("schema 1\n"
          "view old type=text text=old\n"
          "view main layout=row {\n",
          f);
    for (unsigned i = 0; i < 513; ++i)
        fprintf(f, "%suse item\n", i ? "" : "");
    fputs("}\n"
          "view item type=text text=x { style padding=2 }\n"
          "output view=main\n",
          f);
    CHECK(fclose(f) == 0);
    struct gb_declarations *d = style_compile(text);
    __real_free(text);
    struct gb_view_snapshot *before = style_snapshot(d, "old"), *after = style_snapshot(d, "main");
    struct gb_style_engine *engine = nullptr;
    CHECK(gb_style_engine_create(&engine, d, nullptr, 0, 1 << 26) == 0);
    struct gb_style_sheet *old_sheet = nullptr, *new_sheet = nullptr;
    CHECK(gb_style_sheet_prepare(engine, before, &old_sheet, nullptr) == 0 &&
          gb_style_sheet_prepare(engine, after, &new_sheet, nullptr) == 0);

    track_enabled = true;
    arm_counted(SIZE_MAX);
    struct gb_box_tree *tree = nullptr;
    CHECK(gb_box_tree_prepare(new_sheet, 1 << 24, &tree, nullptr) == 0 && wrap_calls == 2 &&
          retained_bytes == gb_box_tree_allocation(tree));
    size_t required = retained_bytes;
    gb_box_tree_release(tree);
    tree = nullptr;
    CHECK(!live_allocs && !retained_bytes);
    CHECK(gb_box_tree_prepare(old_sheet, 1 << 24, &tree, nullptr) == 0);
    struct gb_box_tree *old = tree;
    size_t base = retained_bytes;
    for (size_t i = 0; i < 2; ++i) {
        arm_counted(i);
        CHECK(gb_box_tree_prepare(new_sheet, required, &tree, nullptr) == -ENOMEM && tree == old &&
              retained_bytes == base && live_allocs == 2);
    }
    arm_counted(SIZE_MAX);
    CHECK(gb_box_tree_prepare(new_sheet, required - 1, &tree, nullptr) == -ENOSPC && tree == old &&
          retained_bytes == base);
    gb_box_tree_acquire(old);
    CHECK(gb_box_tree_prepare(new_sheet, required, &tree, nullptr) == 0 && tree != old &&
          retained_bytes == base + required && live_allocs == 4);
    arm_counted(SIZE_MAX);
    CHECK(gb_box_tree_prepare(new_sheet, required, &tree, nullptr) == 0 && !wrap_calls);
    disarm_fault();

    struct gb_box_node node;
    CHECK(gb_box_tree_node(tree, 0, &node) == 0 && node.children == 513 &&
          gb_box_tree_count(tree) == 514);
    track_enabled = false;
    gb_style_sheet_release(old_sheet);
    gb_style_sheet_release(new_sheet);
    gb_view_snapshot_release(before);
    gb_view_snapshot_release(after);
    gb_style_engine_destroy(&engine);
    gb_declarations_destroy(&d);
    track_enabled = true;
    CHECK(gb_box_tree_node(old, 0, &node) == 0 && node.kind == GB_VIEW_TEXT);
    gb_box_tree_release(old);
    gb_box_tree_release(tree);
    CHECK(!live_allocs && !retained_bytes);
    track_enabled = false;
    puts("box tree faults: every allocation, exact quota, sized cleanup, prior-tree retention, "
         "post-owner lifetime and allocation-free reuse passed");
}

/* ---- 3. geometry_fault_test ---------------------------------------------- */
enum { GF_NODES = 33 };
struct gf_input_data {
    uint32_t sources[GF_NODES], parents[GF_NODES], counts[GF_NODES], extents[GF_NODES],
        profiles[GF_NODES];
    uint8_t kinds[GF_NODES];
    struct gb_box_style style;
    size_t references;
};
static const struct gb_box_style *gf_style_at(const void *owner, uint64_t profile)
{
    CHECK(!profile);
    return &((const struct gf_input_data *)owner)->style;
}
static void gf_acquire_input(void *owner)
{
    ++((struct gf_input_data *)owner)->references;
}
static void gf_release_input(void *owner)
{
    CHECK(((struct gf_input_data *)owner)->references > 1);
    --((struct gf_input_data *)owner)->references;
}
static int gf_execute_layout(struct gb_geometry_state *s)
{
    int r = gb_geometry_begin(s, nullptr, 320, 40, GB_LAYOUT_SCALE_1X);
    if (r)
        return r;
    for (;;) {
        struct gb_geometry_query query;
        r = gb_geometry_progress(s, 1000, &query);
        if (r != 0 && r != 1)
            return r == 2 ? 0 : r;
        if (r == 1) {
            double height = isfinite(query.width) ? 10 * ceil(20 / fmax(1, query.width)) : 10;
            struct gb_geometry_measurement value = {
                .content = {{4, 20, 20}, {height, height, height}}, .baseline = {0, 8}};
            r = gb_geometry_answer(s, &query, &value);
            if (r)
                return r;
        }
    }
}
static void test_geometry_fault(void)
{
    track_enabled = false;
    tracker_reset();
    struct gf_input_data data = {.references = 1, .style = gb_box_style_default()};
    data.style.grow = 1;
    for (unsigned i = GB_BOX_PADDING_TOP; i <= GB_BOX_PADDING_LEFT; ++i)
        data.style.lengths[i] = 1;
    for (uint32_t i = 0; i < GF_NODES; ++i) {
        data.sources[i] = data.parents[i] = i;
        data.counts[i] = i ? 0 : GF_NODES - 1;
        data.extents[i] = i ? 1 : GF_NODES;
        data.kinds[i] = (uint8_t)((i ? GB_VIEW_TEXT : GB_VIEW_ROW) | GB_LAYOUT_DIRECT_CHILDREN);
    }
    struct gb_layout_input input = {.count = GF_NODES,
                                    .sources = data.sources,
                                    .parents = data.parents,
                                    .offsets = data.counts,
                                    .children = data.extents,
                                    .profiles = data.profiles,
                                    .kinds = data.kinds,
                                    .owner = &data,
                                    .style = gf_style_at,
                                    .acquire = gf_acquire_input,
                                    .release = gf_release_input,
                                    .implicit = true};

    track_enabled = true;
    arm_counted(SIZE_MAX);
    struct gb_geometry_state *s = nullptr;
    CHECK(gb_geometry_state_create(&s, &input, 1 << 24) == 0 && gf_execute_layout(s) == 0);
    size_t total = wrap_calls;
    CHECK(retained_bytes == gb_geometry_allocation(s) &&
          peak_bytes == gb_geometry_peak_allocation(s));
    gb_geometry_state_destroy(&s);
    CHECK(!live_allocs && !retained_bytes && data.references == 1);

    for (size_t i = 0; i < total; ++i) {
        peak_bytes = 0;
        arm_counted(i);
        int r = gb_geometry_state_create(&s, &input, 1 << 24);
        if (!r)
            r = gf_execute_layout(s);
        CHECK(r == -ENOMEM && (!s || !gb_geometry_snapshot(s)));
        disarm_fault();
        if (s) {
            CHECK(gb_geometry_allocation(s) == retained_bytes && gf_execute_layout(s) == 0);
            struct gb_geometry_frame *frame = gb_geometry_snapshot(s);
            gb_geometry_state_destroy(&s);
            struct gb_geometry_box box;
            CHECK(gb_geometry_frame_box(frame, GF_NODES - 1, &box) == 0 && !box.flags &&
                  box.height == 38);
            gb_geometry_frame_release(frame);
        }
        CHECK(!live_allocs && !retained_bytes && data.references == 1);
    }

    CHECK(gb_geometry_state_create(&s, &input, 1 << 24) == 0 && gf_execute_layout(s) == 0);
    struct gb_geometry_frame *old = gb_geometry_snapshot(s);
    arm_counted(SIZE_MAX);
    CHECK(gf_execute_layout(s) == 0);
    size_t replacement = wrap_calls;
    disarm_fault();
    gb_geometry_frame_release(old);
    gb_geometry_state_destroy(&s);
    CHECK(!live_allocs && !retained_bytes && data.references == 1);

    for (size_t i = 0; i < replacement; ++i) {
        CHECK(gb_geometry_state_create(&s, &input, 1 << 24) == 0 && gf_execute_layout(s) == 0);
        old = gb_geometry_snapshot(s);
        arm_counted(i);
        CHECK(gf_execute_layout(s) == -ENOMEM);
        disarm_fault();
        struct gb_geometry_frame *same = gb_geometry_snapshot(s);
        CHECK(same == old);
        gb_geometry_frame_release(same);
        CHECK(gf_execute_layout(s) == 0);
        gb_geometry_frame_release(old);
        gb_geometry_state_destroy(&s);
        CHECK(!live_allocs && !retained_bytes && data.references == 1);
    }

    CHECK(gb_geometry_state_create(&s, &input, 4096) == 0);
    CHECK(gf_execute_layout(s) == -ENOSPC && !gb_geometry_snapshot(s));
    CHECK(gf_execute_layout(s) == -ENOSPC && !gb_geometry_snapshot(s));
    gb_geometry_state_destroy(&s);
    CHECK(!live_allocs && !retained_bytes && data.references == 1);
    track_enabled = false;
    printf("geometry faults: %zu initial and %zu replacement allocations, sized reclamation, "
           "retry, quota exhaustion and input/frame leases passed\n",
           total, replacement);
}

/* ---- 4. view_fault_test -------------------------------------------------- */
static struct gb_declarations *vf_fixture(void)
{
    const char source[] =
        "schema 1\n"
        "provider p module=p\n"
        "view main layout=row {\n"
        "    actions {\n"
        "        click provider=p action=root\n"
        "        press:any provider=p action=press\n"
        "        wheel:1 provider=p action=wheel { args { value @event=value } }\n"
        "    }\n"
        "    repeat {\n"
        "        source provider=p table=t\n"
        "        column {\n"
        "            actions {\n"
        "                click provider=p action=row {\n"
        "                    source provider=p table=t row=current\n"
        "                    args { v @cell=v }\n"
        "                }\n"
        "            }\n"
        "            use item\n"
        "            text format=\"{v}\" { source provider=p table=u row=0 }\n"
        "        }\n"
        "    }\n"
        "    text tail\n"
        "}\n"
        "view item type=text format=\"{v}\" {\n"
        "    source provider=p table=t row=current\n"
        "    actions {\n"
        "        secondary-click provider=p action=item {\n"
        "            source provider=p table=t row=current\n"
        "            args { v @cell=v }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "output view=main\n";
    return style_compile(source);
}
static struct gb_model *vf_model(uint32_t count, uint64_t base)
{
    const struct gb_column_spec schema = {GB_BYTES_LITERAL("v"), {}, GB_VALUE_U64, false};
    uint32_t length;
    CHECK(gb_model_size(&schema, 1, count, 0, &length) == 0);
    uint8_t *wire = __real_malloc(length);
    CHECK(wire != nullptr);
    struct gb_write_column column;
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, wire, length, &schema, &column, 1, count, 0, base, 11) ==
          0);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(gb_model_write_id(&writer, i, base + i) == 0 &&
              gb_model_write_u64(&writer, i, 0, base + i) == 0);
    struct gb_model *m = nullptr;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&m, wire, length, &error) == 0);
    __real_free_sized(wire, length);
    return m;
}
static int vf_finish(struct gb_view_state *s)
{
    int r;
    unsigned turns = 0;
    do {
        r = gb_view_state_progress(s, 1);
        CHECK(++turns < 10000);
    } while (!r);
    return r;
}
static int vf_exercise(struct gb_declarations *d, struct gb_model *before, struct gb_model *after,
                       size_t budget)
{
    struct gb_view_program *p = nullptr;
    struct gb_view_state *s = nullptr;
    struct gb_view_snapshot *first = nullptr, *second = nullptr;
    struct gb_view_input inputs[3];
    uint32_t table = UINT32_MAX;
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    int r = gb_view_program_create(&p, d, 1 << 24, nullptr);
    if (r)
        goto done;
    uint32_t view = 0;
    for (; view < gb_declarations_view_count(d); ++view) {
        struct gb_config_value key;
        CHECK(gb_config_get(gb_declarations_input(d), gb_declarations_view(d, view)->source,
                            &key) == 0);
        if (key.key.length == 4 && !memcmp(key.key.data, "main", 4))
            break;
    }
    r = gb_view_state_create(&s, p, view, &epochs, budget);
    if (r)
        goto done;
    CHECK(gb_view_program_sources(p) == 3);
    for (uint32_t i = 0; i < 3; ++i) {
        struct gb_view_source_info info;
        CHECK(!gb_view_program_source(p, i, &info));
        bool rows = info.model && info.name.length == 1 && info.name.data[0] == 't';
        inputs[i] = (struct gb_view_input){rows ? before : nullptr, 77, info.model && !rows};
        if (rows)
            table = i;
    }
    CHECK(table < 3);
    r = gb_view_state_begin(s, inputs, 3);
    if (r)
        goto done;
    r = vf_finish(s);
    if (r < 0)
        goto done;
    first = gb_view_state_snapshot(s);
    inputs[table].model = after;
    r = gb_view_state_begin(s, inputs, 3);
    if (r)
        goto done;
    r = gb_view_state_progress(s, 3);
    if (r < 0)
        goto done;
    CHECK(r == 0);
    gb_view_state_cancel(s);
    struct gb_view_snapshot *check = gb_view_state_snapshot(s);
    CHECK(check == first);
    gb_view_snapshot_release(check);
    r = gb_view_state_begin(s, inputs, 3);
    if (!r)
        r = vf_finish(s);
    if (r > 0)
        second = gb_view_state_snapshot(s);
done:
    disarm_fault();
    if (r < 0 && s) {
        struct gb_view_snapshot *unchanged = gb_view_state_snapshot(s);
        CHECK(unchanged == first && !gb_view_state_busy(s));
        gb_view_snapshot_release(unchanged);
        if (first && r == -ENOMEM)
            CHECK(gb_view_state_begin(s, inputs, 3) == 0 && vf_finish(s) == 1);
    }
    gb_view_state_destroy(&s);
    gb_view_program_release(p);
    if (first) {
        CHECK(gb_view_topology_count(gb_view_snapshot_topology(first)) ==
              3 + (uint64_t)gb_model_rows(before) * 4);
        CHECK(gb_model_rows(gb_view_snapshot_sources(first)[table].model) == gb_model_rows(before));
        uint64_t owner;
        uint32_t action;
        CHECK(gb_view_snapshot_match_action(first, 3, GB_TRIGGER_CLICK, 272, &owner, &action) ==
                  1 &&
              owner == 2);
    }
    gb_view_snapshot_release(first);
    gb_view_snapshot_release(second);
    CHECK(!live_allocs && !retained_bytes);
    return r;
}
static void test_view_fault(void)
{
    track_enabled = false;
    tracker_reset();
    struct gb_declarations *d = vf_fixture();
    struct gb_model *before = vf_model(40, 0), *after = vf_model(55, 15);

    track_enabled = true;
    arm_counted(SIZE_MAX);
    CHECK(vf_exercise(d, before, after, 1 << 24) == 1);
    size_t total = wrap_calls;
    CHECK(total > 20);
    for (size_t i = 0; i < total; ++i) {
        arm_counted(i);
        CHECK(vf_exercise(d, before, after, 1 << 24) == -ENOMEM);
    }
    peak_bytes = 0;
    arm_counted(SIZE_MAX);
    struct gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 24, nullptr) == 0);
    size_t required = peak_bytes;
    disarm_fault();
    gb_view_program_release(p);
    CHECK(!live_allocs && !retained_bytes &&
          gb_view_program_create(&p, d, required - 1, nullptr) == -ENOSPC && !p);
    CHECK(!live_allocs && !retained_bytes && gb_view_program_create(&p, d, required, nullptr) == 0);
    gb_view_program_release(p);
    CHECK(!live_allocs && !retained_bytes);
    track_enabled = false;

    gb_model_release(before);
    gb_model_release(after);
    gb_declarations_destroy(&d);
    printf("view faults: all %zu allocation failures, exact program quota, sized reclamation and "
           "prior publication preservation passed\n",
           total);
}

/* ---- 5. styles_fault_test ------------------------------------------------ */
static void test_styles_fault(void)
{
    track_enabled = false;
    tracker_reset();
    char *text = nullptr;
    size_t length = 0;
    FILE *f = open_memstream(&text, &length);
    CHECK(f != nullptr);
    fputs("schema 1\n"
          "theme font_size=\"${a0}\" { tokens {\n",
          f);
    for (unsigned i = 0; i < 64; ++i)
        fprintf(f, "a%u \"${a%u}\"\n", i, i + 1);
    fputs("a64 14\n"
          "}}\n"
          "view old type=text text=old\n"
          "view main layout=row {\n",
          f);
    for (unsigned i = 0; i < 48; ++i)
        fprintf(f,
                "%stext x { style font_size=\"${a0}\" padding=3 { tokens a64=%u { (array)new%u "
                "\"${a0}\" }; font_family \"Noto Sans\" \"Noto Serif\"; extra a=\"${new%u}\" "
                "b=\"${new%u}\" } }\n",
                i ? "" : "", i + 10, i, i, i);
    fputs("}\n"
          "output view=main\n",
          f);
    CHECK(fclose(f) == 0);
    struct gb_declarations *d = style_compile(text);
    __real_free(text);
    struct gb_view_snapshot *old_view = style_snapshot(d, "old"),
                            *candidate = style_snapshot(d, "main");
    uint32_t theme = style_member(d, 0, "theme");

    track_enabled = true;
    size_t total = SIZE_MAX, required = 0;
    for (size_t trial = 0; trial <= total; ++trial) {
        struct gb_style_engine *e = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        disarm_fault();
        CHECK(gb_style_engine_create(&e, d, &theme, 1, 1 << 25) == 0 &&
              gb_style_sheet_prepare(e, old_view, &sheet, nullptr) == 0);
        size_t base = retained_bytes, engine_bytes = gb_style_engine_allocation(e);
        uint64_t contexts = gb_style_engine_contexts(e);
        CHECK(base == engine_bytes);
        struct gb_style_sheet *old = sheet;
        peak_bytes = retained_bytes;
        arm_counted(trial ? trial - 1 : SIZE_MAX);
        int r = gb_style_sheet_prepare(e, candidate, &sheet, nullptr);
        disarm_fault();
        if (!trial) {
            CHECK(r == 0);
            total = wrap_calls;
            required = peak_bytes;
        } else {
            CHECK(r == -ENOMEM && sheet == old && retained_bytes == base &&
                  gb_style_engine_allocation(e) == engine_bytes &&
                  gb_style_engine_contexts(e) == contexts);
            CHECK(gb_style_sheet_prepare(e, candidate, &sheet, nullptr) == 0);
        }
        CHECK(gb_style_engine_allocation(e) == retained_bytes &&
              gb_typography_style(gb_style_sheet_typography(sheet, 48))->size == 57);
        gb_style_engine_destroy(&e);
        gb_style_sheet_release(sheet);
        CHECK(!live_allocs && !retained_bytes);
    }

    for (unsigned i = 0; i < 2; ++i) {
        struct gb_style_engine *e = nullptr;
        struct gb_style_sheet *sheet = nullptr;
        CHECK(gb_style_engine_create(&e, d, &theme, 1, required - i) == 0 &&
              gb_style_sheet_prepare(e, old_view, &sheet, nullptr) == 0);
        struct gb_style_sheet *old = sheet;
        size_t base = retained_bytes;
        int r = gb_style_sheet_prepare(e, candidate, &sheet, nullptr);
        CHECK(i ? r == -ENOSPC && sheet == old && retained_bytes == base : r == 0);
        gb_style_sheet_release(sheet);
        gb_style_engine_destroy(&e);
        CHECK(!live_allocs && !retained_bytes);
    }

    for (size_t i = 0; i < 2; ++i) {
        struct gb_style_engine *e = nullptr;
        arm_counted(i);
        CHECK(gb_style_engine_create(&e, d, &theme, 1, 1 << 25) == -ENOMEM && !e && !live_allocs &&
              !retained_bytes);
        disarm_fault();
    }
    track_enabled = false;
    gb_view_snapshot_release(candidate);
    gb_view_snapshot_release(old_view);
    gb_declarations_destroy(&d);
    printf("style faults: %zu construction allocations, complete cache rollback, retry, sized "
           "cleanup, retained sheet and exact peak quota boundary passed\n",
           total);
}

/* ---- 6. typography_fault_test -------------------------------------------- */
static struct gb_declarations *tf_fixture(void)
{
    char *text = nullptr;
    size_t length = 0;
    FILE *f = open_memstream(&text, &length);
    CHECK(f != nullptr);
    fputs("schema 1\n"
          "theme font_size=\"${size}\" { font_family \"Noto Sans\" \"",
          f);
    for (unsigned i = 0; i < 4096; ++i)
        fputc('x', f);
    fputs("\"\n"
          "features ",
          f);
    for (unsigned i = 0; i < 100; ++i)
        fprintf(f, "%s\"cv%02u=%u\"", i ? " " : " ", i % 40, i);
    fputs("\n"
          "variations wght=500 wdth=90\n"
          "palette_overrides \"0\"=\"#fff\" \"3\"=\"#abc8\"\n"
          "tokens size=14\n"
          "}\n"
          "view main type=text text=x\n"
          "output view=main\n",
          f);
    CHECK(fclose(f) == 0 && length <= UINT32_MAX);
    struct gb_declarations *d = style_compile(text);
    __real_free(text);
    return d;
}
static void test_typography_fault(void)
{
    track_enabled = false;
    tracker_reset();
    struct gb_declarations *d = tf_fixture();
    uint32_t theme = style_member(d, 0, "theme");
    struct gb_style_layer layer = {theme, false};

    track_enabled = true;
    arm_counted(SIZE_MAX);
    struct gb_style_cascade *c = nullptr;
    CHECK(gb_style_cascade_create(&c, d, &layer, 1, 1 << 20, nullptr) == 0);
    size_t cascade_calls = wrap_calls;
    disarm_fault();
    gb_style_cascade_release(c);
    CHECK(!live_allocs && !retained_bytes);

    for (size_t i = 0; i < cascade_calls; ++i) {
        arm_counted(i);
        CHECK(gb_style_cascade_create(&c, d, &layer, 1, 1 << 20, nullptr) == -ENOMEM && !c &&
              !live_allocs && !retained_bytes);
        disarm_fault();
    }

    CHECK(gb_style_cascade_create(&c, d, &layer, 1, 1 << 20, nullptr) == 0);
    size_t base = retained_bytes;
    peak_bytes = base;
    arm_counted(SIZE_MAX);
    struct gb_typography *t = nullptr;
    CHECK(gb_typography_create(&t, c, nullptr, 1 << 20, nullptr) == 0);
    size_t total = wrap_calls, required = peak_bytes - base;
    disarm_fault();
    gb_typography_destroy(&t);
    CHECK(retained_bytes == base);

    for (size_t i = 0; i < total; ++i) {
        arm_counted(i);
        CHECK(gb_typography_create(&t, c, nullptr, 1 << 20, nullptr) == -ENOMEM && !t &&
              retained_bytes == base);
        disarm_fault();
    }

    CHECK(gb_typography_create(&t, c, nullptr, required, nullptr) == 0);
    CHECK(gb_typography_style(t)->size == 14);
    struct gb_typography *held = t;
    CHECK(gb_typography_create(&t, c, nullptr, 1, nullptr) == -ENOSPC && t == held);
    gb_style_cascade_release(c);
    track_enabled = false;
    gb_declarations_destroy(&d);
    track_enabled = true;
    uint32_t bytes;
    CHECK(gb_text_prefix_size(gb_typography_style(t), &bytes) == 0);
    gb_typography_destroy(&t);
    CHECK(!live_allocs && !retained_bytes);
    track_enabled = false;
    printf("typography faults: %zu cascade and %zu compiler allocations, sized cleanup and "
           "retained input owners passed\n",
           cascade_calls, total);
}

/* ---- 7. paint_fault_test ------------------------------------------------- */
static void pf_inspect_hits(const struct gb_paint_frame *frame, bool enabled)
{
    CHECK(gb_paint_frame_hit_count(frame) == (enabled ? 5u : 0u));
    if (!enabled)
        return;
    const struct gb_paint_hit *hits = gb_paint_frame_hits(frame);
    for (unsigned i = 0; i < 5; ++i)
        CHECK(hits[i].frame == 4 - i);
    CHECK(hits[0].box.left == 40 && hits[0].box.right == 100 && hits[1].box.top == 20 &&
          hits[1].box.right == 40 && hits[2].box.bottom == 20 && hits[2].box.right == 40);
}
static void test_paint_fault(void)
{
    track_enabled = false;
    tracker_reset();
    struct paint_layout layout;
    struct gb_geometry_frame *geometry = paint_geometry(&layout);
    struct paint_content content;
    content_init(&content, "hello");
    struct gb_paint_source source = content_source(&content);

    track_enabled = true;
    size_t tested = 0;
    const size_t budgets[] = {1 << 20, 800};
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        source.hit_test = scenario >= 2;
        struct gb_paint_frame *frame = nullptr;
        arm_counted(SIZE_MAX);
        CHECK(gb_paint_prepare(geometry, &source, 1, 1, budgets[scenario & 1], &frame, nullptr) ==
                  0 &&
              retained_bytes == gb_paint_frame_allocation(frame));
        disarm_fault();
        pf_inspect_hits(frame, source.hit_test);
        size_t total = wrap_calls;
        CHECK(total >= 3 && content.references == 1);
        tested += total;
        for (size_t i = 0; i < total; ++i) {
            struct gb_paint_frame *old = frame;
            size_t original = retained_bytes;
            arm_counted(i);
            CHECK(gb_paint_prepare(geometry, &source, 1, 2, budgets[scenario & 1], &frame,
                                   nullptr) == -ENOMEM &&
                  frame == old && retained_bytes == original && content.references == 1);
            disarm_fault();
            pf_inspect_hits(frame, source.hit_test);
            CHECK(gb_paint_prepare(geometry, &source, 1, 2, budgets[scenario & 1], &frame,
                                   nullptr) == 0 &&
                  retained_bytes == gb_paint_frame_allocation(frame) && content.references == 1);
            pf_inspect_hits(frame, source.hit_test);
        }
        gb_paint_frame_release(frame);
        CHECK(!live_allocs && !retained_bytes && !content.references);
    }
    track_enabled = false;
    content_destroy(&content);
    gb_geometry_frame_release(geometry);
    CHECK(!layout.references);
    printf("paint faults: all %zu construction allocations, failed replacement, retry and exact "
           "retained capacity passed\n",
           tested);
}

/* ---- 8. hit_fault_test --------------------------------------------------- */
static int make_ghi2_header_fd(uint32_t flags, uint64_t boxes, uint64_t count, uint64_t scrolls)
{
    uint8_t h[64] = {};
    memcpy(h, "GHI2", 4);
    gb_put_u32(h + 4, flags);
    gb_put_u64(h + 8, 31);
    gb_put_u64(h + 16, 17);
    gb_put_u64(h + 24, 5);
    gb_put_u64(h + 32, boxes);
    gb_put_u32(h + 40, 100);
    gb_put_u32(h + 44, 40);
    gb_put_u64(h + 48, count);
    gb_put_u64(h + 56, scrolls);
    int fd = __real_memfd_create("ghi2-bad", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && write(fd, h, sizeof(h)) == (ssize_t)sizeof(h));
    CHECK(__real_fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ==
          0);
    return fd;
}
static void test_hit_fault(void)
{
    track_enabled = false;
    tracker_reset();
    /* Verify GHI2 header index-width & overflow bounds through public gb_hit_image_map */
    {
        uint64_t boundary = (uint64_t)UINT32_MAX + 1;
        struct gb_hit_context ctx = {.scene = 31,
                                     .geometry = 17,
                                     .sources = 5,
                                     .boxes = boundary + 1,
                                     .width = 100,
                                     .height = 40};
        struct gb_hit_image *bad_img = nullptr;
        int bfd = make_ghi2_header_fd(0, boundary + 1, 0, 0);
        CHECK(gb_hit_image_map(&bad_img, bfd, &ctx, SIZE_MAX) == -EPROTO && !bad_img);
        __real_close(bfd);

        ctx.boxes = 2;
        bfd = make_ghi2_header_fd(0, 2, 0, 1); /* scrolls != 0 without SCROLL_EXTENTS */
        CHECK(gb_hit_image_map(&bad_img, bfd, &ctx, SIZE_MAX) == -EPROTO && !bad_img);
        __real_close(bfd);

        ctx.boxes = UINT64_MAX;
        bfd = make_ghi2_header_fd(2 /* FRAME_WIDE */, UINT64_MAX, 0, 0);
        CHECK(gb_hit_image_map(&bad_img, bfd, &ctx, SIZE_MAX) < 0 && !bad_img);
        __real_close(bfd);
    }

    struct paint_layout layout;
    struct gb_geometry_frame *geometry = paint_geometry(&layout);
    struct paint_content content;
    content_init(&content, "hit fault");
    struct gb_paint_source source = content_source(&content);
    source.hit_test = true;
    struct gb_paint_frame *paint = nullptr;
    CHECK(gb_paint_prepare(geometry, &source, 31, 17, 1 << 20, &paint, nullptr) == 0);
    unsigned baseline = open_fd_count();

    track_enabled = true;
    const struct {
        enum fault_op op;
        int err;
    } prep_scenarios[] = {{F_MEMFD, EMFILE},
                          {F_TRUNCATE, ENOSPC},
                          {F_MMAP_WRITE, ENOMEM},
                          {F_MUNMAP, EIO},
                          {F_FCNTL_ADD_SEALS, EPERM}};
    for (unsigned i = 0; i < sizeof(prep_scenarios) / sizeof(prep_scenarios[0]); ++i) {
        arm_op(prep_scenarios[i].op, prep_scenarios[i].err);
        int output = 77;
        CHECK(gb_hit_image_prepare(&output, paint, 17, GB_HIT_ORDERED, 1 << 20) ==
                  -prep_scenarios[i].err &&
              output == 77 && !fault_armed && !live_maps && !live_allocs &&
              open_fd_count() == baseline);
    }

    int fd = -1;
    CHECK(gb_hit_image_prepare(&fd, paint, 17, GB_HIT_ORDERED, 1 << 20) == 0);
    struct gb_hit_context expected = {
        .scene = 31, .geometry = 17, .sources = 5, .boxes = 5, .width = 100, .height = 40};
    struct gb_hit_image *image = nullptr;
    CHECK(gb_hit_image_map(&image, fd, &expected, 1 << 20) == 0 && live_maps == 1 &&
          live_allocs == 1);

    struct gb_hit_image *same = image;
    CHECK(!gb_hit_image_refresh(&image, fd, &expected, 1 << 20) && image == same && live_maps == 1);
    /* An independent sealed file exercises admission failure and replacement. */
    CHECK(!close(fd));
    CHECK(!gb_hit_image_prepare(&fd, paint, 17, GB_HIT_ORDERED, 1 << 20));
    const struct {
        enum fault_op op;
        int err;
        int expect_ret;
    } map_scenarios[] = {{F_FCNTL_GET_SEALS, EIO, -EIO},
                         {F_FSTAT, EIO, -EIO},
                         {F_PREAD_SHORT, 0, -EPROTO},
                         {F_MMAP_READ, ENOMEM, -ENOMEM},
                         {F_ALLOC, ENOMEM, -ENOMEM}};
    for (unsigned i = 0; i < sizeof(map_scenarios) / sizeof(map_scenarios[0]); ++i) {
        struct gb_hit_image *old = image;
        arm_op(map_scenarios[i].op, map_scenarios[i].err);
        uint64_t hit;
        CHECK(gb_hit_image_map(&image, fd, &expected, 1 << 20) == map_scenarios[i].expect_ret &&
              image == old && !fault_armed && live_maps == 1 && live_allocs == 1 &&
              open_fd_count() == baseline + 1 && __real_fcntl(fd, F_GETFD) >= 0 &&
              gb_hit_image_query(image, 5, 5, &hit) == 1 && hit == 2);
    }

    struct gb_hit_image *old = image;
    gb_hit_image_acquire(old);
    CHECK(gb_hit_image_map(&image, fd, &expected, 1 << 20) == 0 && image != old && live_maps == 2);
    CHECK(close(fd) == 0);
    track_enabled = false;
    gb_paint_frame_release(paint);
    gb_geometry_frame_release(geometry);
    content_destroy(&content);
    CHECK(!layout.references);
    track_enabled = true;
    uint64_t hit;
    CHECK(gb_hit_image_query(old, 80, 5, &hit) == 1 && hit == 4);
    gb_hit_image_release(old);
    gb_hit_image_release(image);
    CHECK(!live_maps && !live_allocs && open_fd_count() == baseline);
    track_enabled = false;
    puts("hit failures: header bounds, FD creation/truncation/sealing, map/read/allocation "
         "rollback, unchanged replacement and independent mapping lifetime passed");
}

/* ---- 9. scene_image_fault_test ------------------------------------------- */
static int sif_empty_item(const void *owner, uint64_t node, uint64_t source,
                          struct gb_scene_image_item *out)
{
    (void)owner;
    (void)node;
    (void)source;
    *out = (struct gb_scene_image_item){0};
    return 0;
}
static void test_scene_image_fault(void)
{
    size_t tested = 0;
    for (unsigned mode = 0; mode < 3; ++mode) {
        track_enabled = false;
        tracker_reset();
        struct paint_layout layout;
        struct gb_geometry_frame *frame = paint_geometry_variant(&layout, 4);
        struct scene_content content = make_scene_content();
        struct gb_scene_image_source source = scene_source(frame, &content);
        struct pixel_scene_content pixels = {.references = {{1, 0}, {1, 1}}};
        uint8_t kinds[5] = {GB_VIEW_ROW, GB_VIEW_COLUMN, GB_VIEW_ROW, GB_VIEW_ROW, GB_VIEW_ROW};
        if (mode == 1) {
            source.layout.kinds = kinds;
            source.fonts = 0;
            source.font = nullptr;
            source.item = sif_empty_item;
        } else if (mode == 2)
            source = pixel_scene_source(&pixels);

        unsigned before = open_fd_count();
        track_enabled = true;
        arm_counted(SIZE_MAX);
        int fd = -1;
        CHECK(gb_scene_image_prepare(&fd, &source, 10, 1, 1 << 20, nullptr) == 0 && fd >= 0 &&
              !live_allocs && !live_maps);
        size_t preparation = wrap_calls;
        disarm_fault();
        CHECK(close(fd) == 0 && open_fd_count() == before);
        tested += preparation;
        for (size_t i = 0; i < preparation; ++i) {
            arm_counted(i);
            fd = -1;
            struct gb_scene_image_error error;
            CHECK(gb_scene_image_prepare(&fd, &source, 10, 1, 1 << 20, &error) == -ENOMEM &&
                  fd == -1 && error.error == -ENOMEM && !live_allocs && !live_maps &&
                  open_fd_count() == before);
            disarm_fault();
            CHECK(gb_scene_image_prepare(&fd, &source, 10, 1, 1 << 20, nullptr) == 0 &&
                  close(fd) == 0 && !live_allocs && !live_maps && open_fd_count() == before);
        }

        CHECK(gb_scene_image_prepare(&fd, &source, 10, 1, 1 << 20, nullptr) == 0);
        arm_counted(SIZE_MAX);
        struct gb_scene_image *image = nullptr;
        CHECK(gb_scene_image_map(&image, fd, 1 << 20, nullptr) == 0);
        size_t adoption = wrap_calls;
        disarm_fault();
        gb_scene_image_release(image);
        CHECK(!live_allocs && !live_maps);
        tested += adoption;
        for (size_t i = 0; i < adoption; ++i) {
            arm_counted(i);
            image = (void *)(uintptr_t)1;
            CHECK(gb_scene_image_map(&image, fd, 1 << 20, nullptr) == -ENOMEM &&
                  image == (void *)(uintptr_t)1 && !live_allocs && !live_maps);
            disarm_fault();
        }
        CHECK(close(fd) == 0 && open_fd_count() == before);
        track_enabled = false;
        gb_geometry_frame_release(frame);
        CHECK(!layout.references);
    }
    printf("scene image faults: %zu preparation/adoption failure points, unchanged outputs, retry "
           "and exact FD/mapping/allocation cleanup passed\n",
           tested);
}

/* ---- 10. arena_fault_test ------------------------------------------------ */
struct af_owner_check {
    struct gb_pixel_arena *arena;
    unsigned seen;
    uint64_t last;
};
static bool af_inspect_owner(void *context, void *owner)
{
    struct af_owner_check *check = context;
    struct gb_pixel_slot **bound = owner;
    struct gb_pixel_layout layout;
    CHECK(*bound && !gb_pixel_layout(*bound, &layout) && layout.offset >= check->last);
    check->last = layout.offset + layout.bytes;
    ++check->seen;
    struct gb_pixel_slot *forbidden = nullptr;
    CHECK(gb_pixel_allocate(check->arena, 1, 1, &forbidden) == -EDEADLK && !forbidden &&
          gb_pixel_free(bound) == -EDEADLK && *bound);
    return true;
}
struct af_foreign_ctx {
    struct gb_pixel_arena *arena;
    struct gb_pixel_slot *slot;
};
static void *af_foreign(void *data)
{
    struct af_foreign_ctx *ctx = data;
    struct gb_pixel_slot *slot = ctx->slot, *allocated = nullptr;
    struct gb_pixel_arena *arena = ctx->arena;
    struct gb_pixel_layout layout;
    CHECK(gb_pixel_layout(slot, &layout) == -EXDEV && gb_pixel_free(&slot) == -EXDEV &&
          slot == ctx->slot);
    CHECK(gb_pixel_allocate(arena, 1, 1, &allocated) == -EXDEV && !allocated &&
          gb_pixel_arena_fd(arena) == -EXDEV && gb_pixel_arena_destroy(&arena) == -EXDEV);
    return nullptr;
}
static void test_arena_fault(void)
{
    track_enabled = false;
    tracker_reset();
    {
        struct gb_pixel_arena *a = nullptr;
        struct gb_pixel_slot *slots[57] = {};
        uint32_t seed = 71365, cap = 4096 * 43 + 331, live_count = 0;
        CHECK(!gb_pixel_arena_create(&a, cap));
        for (unsigned i = 0; i < 2400; ++i) {
            seed = seed * 1664525u + 1013904223u;
            struct gb_pixel_slot **p = &slots[(seed >> 8) % 57];
            if (*p) {
                CHECK(!gb_pixel_free(p));
                --live_count;
            } else {
                int r = gb_pixel_allocate_cached(a, 1 + seed % 257, 1 + (seed >> 20) % 81, p, p,
                                                 nullptr);
                CHECK(!r || r == -ENOSPC);
                if (!r)
                    ++live_count;
            }
            struct af_owner_check c = {.arena = a};
            struct gb_pixel_window window;
            CHECK(!gb_pixel_arena_plan(a, cap, af_inspect_owner, &c, &window) &&
                  c.seen == live_count && !window.after);
        }
        for (unsigned i = 0; i < 57; ++i)
            CHECK(!gb_pixel_free(slots + i));
        CHECK(!gb_pixel_arena_destroy(&a));
    }

    unsigned before = open_fd_count();
    track_enabled = true;
    /* Create fails on calloc(arena) -> at=0, or memfd_create -> at=1 */
    for (size_t at = 0; at < 2; ++at) {
        arm_counted(at);
        struct gb_pixel_arena *arena = nullptr;
        CHECK(gb_pixel_arena_create(&arena, 100000) == -ENOMEM && !arena);
        disarm_fault();
        CHECK(open_fd_count() == before);
    }

    for (size_t at = 0; at < 2; ++at) {
        disarm_fault();
        struct gb_pixel_arena *arena = nullptr;
        CHECK(gb_pixel_arena_create(&arena, 100000) == 0);
        arm_counted(at);
        struct gb_pixel_slot *slot = nullptr;
        CHECK(gb_pixel_allocate(arena, 100, 100, &slot) == -ENOMEM && !slot);
        disarm_fault();
        CHECK(gb_pixel_allocate(arena, 100, 100, &slot) == 0);
        struct gb_pixel_layout layout;
        CHECK(gb_pixel_layout(slot, &layout) == 0 && layout.offset == 0);
        gb_render_publish(layout.control, 17);
        struct af_foreign_ctx fctx = {arena, slot};
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, af_foreign, &fctx) &&
              !pthread_join(thread, nullptr));
        arm_op(F_MUNMAP, ENOMEM);
        CHECK(gb_pixel_free(&slot) == -ENOMEM && slot && gb_pixel_arena_destroy(&arena) == -EBUSY);
        CHECK(gb_render_observe(layout.control) == 17);
        arm_op(F_FALLOCATE, EIO);
        CHECK(gb_pixel_free(&slot) == -EIO && !slot);
        CHECK(gb_pixel_allocate(arena, 100, 100, &slot) == 0 &&
              gb_pixel_layout(slot, &layout) == 0 && layout.offset == 0 &&
              gb_render_observe(layout.control) == 0);
        CHECK(gb_pixel_free(&slot) == 0 && !slot);
        arm_op(F_CLOSE_AFTER, EIO);
        CHECK(gb_pixel_arena_destroy(&arena) == -EIO && !arena);
        CHECK(open_fd_count() == before);
    }
    track_enabled = false;
    puts("pixel arena failures: transactional admission, foreign owner, retryable unmap and "
         "consumed reclamation/close errors passed");
}

/* ---- 11. pixel_asset_fault_test + pixel_directory_fault ------------------ */
static void test_pixel_asset_and_directory_fault(void)
{
    track_enabled = false;
    tracker_reset();
    uint8_t wire[48] = {};
    gb_put_u32(wire, GB_PIXELS_MAGIC);
    gb_put_u32(wire + 4, GB_PIXELS_ARGB8);
    gb_put_u64(wire + 8, sizeof(wire));
    gb_put_u32(wire + 16, 1);
    gb_put_u32(wire + 24, 1);
    gb_put_u32(wire + 28, 1);
    gb_put_u64(wire + 32, 44);
    memcpy(wire + 44, (uint8_t[]){128, 255, 0, 20}, 4);

    track_enabled = true;
    struct gb_pixel_pool *pool = (void *)(uintptr_t)1;
    arm_op(F_ALLOC, ENOMEM);
    CHECK(gb_pixel_pool_create(&pool, 1 << 20, 16) == -ENOMEM && pool == (void *)(uintptr_t)1);
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 16));
    struct gb_pixel_asset *source = nullptr, *held = nullptr;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(wire), &source) &&
          !gb_pixel_upload_append(source, (struct gb_bytes){wire, sizeof(wire)}) &&
          !gb_pixel_upload_finish(&source, &held, nullptr));
    size_t stable = gb_pixel_pool_usage(pool).bytes;

    const enum fault_op start_ops[] = {F_ALLOC, F_MEMFD, F_TRUNCATE, F_MMAP_ANY};
    for (unsigned i = 0; i < sizeof(start_ops) / sizeof(*start_ops); ++i) {
        struct gb_pixel_asset *out = (void *)(uintptr_t)1;
        arm_op(start_ops[i], ENOMEM);
        CHECK(gb_pixel_upload_begin(pool, sizeof(wire), &out) == -ENOMEM && !fault_armed &&
              out == (void *)(uintptr_t)1 && gb_pixel_pool_usage(pool).bytes == stable &&
              live_maps == 1 && live_memfds == 1);
    }

    const enum fault_op finish_ops[] = {F_MUNMAP, F_FCNTL_ADD_SEALS, F_MMAP_ANY};
    for (unsigned i = 0; i < sizeof(finish_ops) / sizeof(*finish_ops); ++i) {
        CHECK(!gb_pixel_upload_begin(pool, sizeof(wire), &source) &&
              !gb_pixel_upload_append(source, (struct gb_bytes){wire, sizeof(wire)}));
        struct gb_pixel_asset *out = (void *)(uintptr_t)1;
        arm_op(finish_ops[i], ENOMEM);
        CHECK(gb_pixel_upload_finish(&source, &out, nullptr) == -ENOMEM && !source &&
              !fault_armed && out == (void *)(uintptr_t)1 &&
              gb_pixel_pool_usage(pool).bytes == stable && live_maps == 1 && live_memfds == 1);
    }

    const enum fault_op map_ops[] = {F_ALLOC, F_FCNTL_DUPFD, F_MMAP_ANY};
    for (unsigned i = 0; i < sizeof(map_ops) / sizeof(*map_ops); ++i) {
        struct gb_pixel_asset *out = (void *)(uintptr_t)1;
        arm_op(map_ops[i], ENOMEM);
        CHECK(gb_pixel_asset_map(pool, gb_pixel_asset_fd(held), &out, nullptr) == -ENOMEM &&
              !fault_armed && out == (void *)(uintptr_t)1 &&
              gb_pixel_pool_usage(pool).bytes == stable && live_maps == 1 && live_memfds == 1);
    }

    /* Pixel directory initial & growth allocation OOM rollback */
    struct gb_pixel_directory *dir = nullptr;
    CHECK(!gb_pixel_directory_create(&dir, pool));
    size_t dir_base = gb_pixel_pool_usage(pool).bytes;
    for (size_t at = 0; at < 2; ++at) {
        gb_pixel_handle cur = 777;
        arm_counted(at);
        CHECK(gb_pixel_directory_begin(dir, sizeof(wire), &cur) == -ENOMEM && cur == 777 &&
              !gb_pixel_directory_count(dir) && gb_pixel_pool_usage(pool).bytes == dir_base);
        disarm_fault();
    }
    gb_pixel_handle handles[8];
    for (unsigned i = 0; i < 8; ++i)
        CHECK(!gb_pixel_directory_begin(dir, sizeof(wire), &handles[i]));
    dir_base = gb_pixel_pool_usage(pool).bytes;
    for (size_t at = 0; at < 2; ++at) {
        gb_pixel_handle cur = 777;
        arm_counted(at);
        CHECK(gb_pixel_directory_begin(dir, sizeof(wire), &cur) == -ENOMEM && cur == 777 &&
              gb_pixel_directory_count(dir) == 8 && gb_pixel_pool_usage(pool).bytes == dir_base);
        disarm_fault();
    }
    gb_pixel_directory_destroy(&dir);

    struct gb_pixel_representation p;
    CHECK(!gb_pixels_at(gb_pixel_asset_family(held), 0, &p) && p.pixels[0] == 255 &&
          p.pixels[3] == 128);
    gb_pixel_asset_release(held);
    gb_pixel_pool_release(pool);
    CHECK(!live_maps && !live_memfds && !live_allocs);
    track_enabled = false;
    puts("pixel asset & directory failures: allocation, create, resize, mapping, sealing, dupfd "
         "and directory growth rollback passed");
}

/* ---- 12. model_image_fault_test ------------------------------------------ */
static void test_model_image_fault(void)
{
    track_enabled = false;
    tracker_reset();
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("x"), {}, GB_VALUE_TEXT, false};
    uint8_t bytes[128];
    uint32_t length;
    struct gb_model_writer writer;
    struct gb_write_column field;
    CHECK(gb_model_size(&spec, 1, 1, 3, &length) == 0 && length <= sizeof(bytes));
    CHECK(gb_model_write_begin(&writer, bytes, length, &spec, &field, 1, 1, 3, 1, 1) == 0 &&
          gb_model_write_text(&writer, 0, 0, GB_BYTES_LITERAL("abc")) == 0);

    const struct {
        enum fault_op op;
        int err;
        int expect_ret;
    } prep[] = {{F_MEMFD, EMFILE, -EMFILE},
                {F_ALLOC, ENOMEM, -ENOMEM},
                {F_PWRITEV_FAIL, ENOSPC, -ENOSPC},
                {F_PWRITEV_ZERO, 0, -EIO},
                {F_PWRITEV_PARTIAL_ERR, ENOSPC, -ENOSPC},
                {F_FCNTL_ADD_SEALS, EBUSY, -EBUSY}};
    struct gb_model_error error;
    unsigned before = open_fd_count();
    track_enabled = true;
    int fd = -1;
    for (unsigned i = 0; i < sizeof(prep) / sizeof(prep[0]); ++i) {
        writev_calls = 0;
        writev_cursor = 0;
        arm_op(prep[i].op, prep[i].err);
        CHECK(gb_model_prepare_file(&fd, bytes, length, 1024, &error) == prep[i].expect_ret &&
              error.error == prep[i].expect_ret && fd == -1 && !live_maps &&
              open_fd_count() == before);
        disarm_fault();
    }

    writev_calls = 0;
    writev_cursor = 0;
    writer.text[0] = 0xff;
    CHECK(gb_model_prepare_file(&fd, bytes, length, 1024, &error) == -EILSEQ && fd == -1 &&
          !live_maps && open_fd_count() == before);
    writer.text[0] = 'a';
    CHECK(gb_model_prepare_file(&fd, bytes, length, 1024, &error) == 0 && !live_maps);
    uint8_t canonical[1024];
    ssize_t encoded = __real_pread(fd, canonical, sizeof(canonical), 0);
    CHECK(encoded > 0);
    for (unsigned limit = 1; limit < 64; limit += 6) {
        writev_short_limit = limit;
        writev_eintr_first = true;
        writev_calls = 0;
        writev_cursor = 0;
        int fragmented = -1;
        CHECK(gb_model_prepare_file(&fragmented, bytes, length, 1024, &error) == 0 &&
              writev_calls > 2 && writev_cursor == (size_t)encoded);
        uint8_t observed[1024];
        CHECK(__real_pread(fragmented, observed, sizeof(observed), 0) == encoded &&
              !memcmp(observed, canonical, (size_t)encoded) && close(fragmented) == 0);
    }
    writev_short_limit = 0;
    writev_eintr_first = false;

    const struct {
        enum fault_op op;
        int err;
    } adopt[] = {
        {F_FCNTL_GET_SEALS, EINVAL}, {F_FSTAT, EIO}, {F_MMAP_ANY, ENOMEM}, {F_ALLOC, ENOMEM}};
    for (unsigned i = 0; i < sizeof(adopt) / sizeof(adopt[0]); ++i) {
        arm_op(adopt[i].op, adopt[i].err);
        struct gb_model *model = nullptr;
        CHECK(gb_model_map_trusted(&model, fd, 1024, &error) == -adopt[i].err && !model &&
              error.error == -adopt[i].err && !live_maps && __real_fcntl(fd, F_GETFD) >= 0 &&
              open_fd_count() == before + 1);
        disarm_fault();
    }

    struct gb_model *model = nullptr;
    CHECK(gb_model_map_trusted(&model, fd, 1024, &error) == 0 && live_maps == 1);
    gb_model_acquire(model);
    gb_model_release(model);
    CHECK(live_maps == 1);
    gb_model_release(model);
    CHECK(!live_maps && close(fd) == 0 && open_fd_count() == before);

    for (unsigned stage = 0; stage < 2; ++stage) {
        fflush(nullptr);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            struct rlimit no_core = {};
            CHECK(setrlimit(RLIMIT_CORE, &no_core) == 0);
            writev_calls = 0;
            writev_cursor = 0;
            CHECK(gb_model_prepare_file(&fd, bytes, length, 1024, &error) == 0);
            if (!stage) {
                /* Fail allocation inside gb_model_map_trusted AND fail rollback munmap -> abort! */
                arm_op(F_ALLOC_AND_MUNMAP, ENOMEM);
                (void)gb_model_map_trusted(&model, fd, 1024, &error);
            } else {
                CHECK(gb_model_map_trusted(&model, fd, 1024, &error) == 0 && close(fd) == 0);
                arm_op(F_MUNMAP, EINVAL);
                gb_model_release(model);
            }
            _Exit(1);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGABRT);
    }
    CHECK(!live_maps && open_fd_count() == before);
    track_enabled = false;
    puts("model image failures: allocation/create/write/seal/adoption unwind, EINTR/short/zero "
         "writes, borrowed FD preservation and fatal-unmap policy passed");
}

/* ---- 13. native_layout_scene_fault_test ---------------------------------- */
struct af_box_style {
    struct gb_box_style style;
    struct gb_box_ext ext;
};
struct af_tree {
    unsigned refs;
    uint32_t count;
    struct af_box_style styles[8];
    uint32_t sources[8], parents[8], offsets[9], children[8], profiles[8];
    uint8_t kinds[8];
};
static const struct gb_box_style *af_style(const void *o, uint64_t idx)
{
    const struct af_tree *t = o;
    return idx < t->count ? &t->styles[idx].style : nullptr;
}
static void af_acq(void *o)
{
    ++((struct af_tree *)o)->refs;
}
static void af_rel(void *o)
{
    struct af_tree *t = o;
    CHECK(t->refs > 0);
    --t->refs;
}
static struct gb_layout_input af_build_triband(struct af_tree *t, bool with_extra)
{
    memset(t, 0, sizeof(*t));
    t->refs = 1;
    t->count = with_extra ? 6 : 5;
    for (uint32_t i = 0; i < t->count; ++i) {
        t->styles[i].style = gb_box_style_default();
        t->profiles[i] = i;
    }
    /* 0: BAR_TRIBAND, 1: START, 2: TABULAR leaf, 3: CENTER, 4: END (, 5: extra leaf in START) */
    t->sources[0] = 1;
    t->kinds[0] = GB_VIEW_TRIBAND;
    t->sources[1] = 2;
    t->parents[1] = 1;
    t->kinds[1] = GB_VIEW_ROW;
    t->sources[2] = 10;
    t->parents[2] = 1;
    t->kinds[2] = GB_VIEW_TEXT;
    t->styles[2].style.firewall = GB_BOX_FIREWALL_TABULAR;
    t->sources[3] = 3;
    t->parents[3] = 3;
    t->kinds[3] = GB_VIEW_ROW;
    t->sources[4] = 4;
    t->parents[4] = 4;
    t->kinds[4] = GB_VIEW_ROW;
    if (with_extra) {
        t->sources[5] = 11;
        t->parents[5] = 4;
        t->kinds[5] = GB_VIEW_TEXT;
    }
    uint32_t cnt[8] = {0};
    for (uint32_t i = 1; i < t->count; ++i)
        ++cnt[i - t->parents[i]];
    t->offsets[0] = 0;
    for (uint32_t i = 0; i < t->count; ++i)
        t->offsets[i + 1] = t->offsets[i] + cnt[i];
    uint32_t cur[8];
    memcpy(cur, t->offsets, t->count * sizeof(uint32_t));
    for (uint32_t i = 1; i < t->count; ++i)
        t->children[cur[i - t->parents[i]]++] = i;
    return (struct gb_layout_input){.count = t->count,
                                    .sources = t->sources,
                                    .parents = t->parents,
                                    .offsets = t->offsets,
                                    .children = t->children,
                                    .profiles = t->profiles,
                                    .kinds = t->kinds,
                                    .owner = t,
                                    .style = af_style,
                                    .acquire = af_acq,
                                    .release = af_rel};
}
static int af_run_scaled(struct gb_geometry_state *s, const struct gb_layout_input *in,
                         double leaf_w)
{
    int r = gb_geometry_begin(s, in, 300, 32, 160);
    if (r)
        return r;
    for (;;) {
        struct gb_geometry_query q;
        r = gb_geometry_progress(s, 32, &q);
        if (r < 0)
            return r;
        if (r == 2)
            return 0;
        if (r == 1) {
            struct gb_geometry_measurement m = {.content = {{leaf_w, leaf_w, leaf_w}, {16, 16, 16}},
                                                .baseline = {0, 12}};
            r = gb_geometry_answer(s, &q, &m);
            if (r)
                return r;
        }
    }
}
struct af_paint_ctx {
    unsigned refs;
    struct gb_visual_style rvis;
    struct gb_text_run run;
};
static void afp_acq(void *o)
{
    ++((struct af_paint_ctx *)o)->refs;
}
static void afp_rel(void *o)
{
    struct af_paint_ctx *p = o;
    CHECK(p->refs > 0);
    --p->refs;
}
static int afp_item(const void *o, uint64_t node, uint64_t source, struct gb_paint_item *out)
{
    (void)source;
    const struct af_paint_ctx *p = o;
    memset(out, 0, sizeof(*out));
    if (node == 0) {
        out->interactive = GB_PAINT_INTERACTIVE_NO;
        return 0;
    }
    out->background = 0xff223344u;
    out->interactive = GB_PAINT_INTERACTIVE_YES;
    if (node == 1)
        out->visual = &p->rvis;
    if (node == 2)
        out->text = &p->run;
    if (node == 3) {
        out->has_box_override = true;
        out->has_box_override_phys = true;
        out->box_override_sp120 = (struct gb_layout_log_box){120 * 120, 0, 160 * 120, 32 * 120};
        out->box_override_phys = (struct gb_layout_phys_box){160, 0, 213, 43};
    }
    return 0;
}

static void test_native_layout_scene_fault(void)
{
    track_enabled = false;
    tracker_reset();
    struct af_tree t1, t2;
    struct gb_layout_input in1 = af_build_triband(&t1, false);
    struct gb_layout_input in2 = af_build_triband(&t2, true);

    /* 1. OOM fault injection across native BAR_TRIBAND initial solve + live reconciliation +
     * commit_patches */
    track_enabled = true;
    arm_counted(SIZE_MAX);
    struct gb_geometry_state *s = nullptr;
    CHECK(gb_geometry_state_create(&s, &in1, 1 << 24) == 0 && af_run_scaled(s, nullptr, 60) == 0);
    CHECK(retained_bytes == gb_geometry_allocation(s) &&
          peak_bytes == gb_geometry_peak_allocation(s));
    size_t init_allocs = wrap_calls;
    arm_counted(SIZE_MAX);
    CHECK(af_run_scaled(s, &in2, 55) == 0);
    size_t rec_allocs = wrap_calls;
    struct gb_geometry_measurement m52 = {.content = {{52, 52, 52}, {16, 16, 16}},
                                          .baseline = {0, 12}};
    arm_counted(SIZE_MAX);
    CHECK(gb_geometry_patch_leaf_invalidate(s, 10, &m52) == 0 &&
          gb_geometry_commit_patches(s, 300, 32, 160) == 0);
    size_t patch_allocs = wrap_calls;
    disarm_fault();
    gb_geometry_state_destroy(&s);
    CHECK(!live_allocs && !retained_bytes && t1.refs == 1 && t2.refs == 1);

    for (size_t i = 0; i < init_allocs; ++i) {
        arm_counted(i);
        int r = gb_geometry_state_create(&s, &in1, 1 << 24);
        if (!r)
            r = af_run_scaled(s, nullptr, 60);
        CHECK(r == -ENOMEM && (!s || !gb_geometry_snapshot(s)));
        disarm_fault();
        if (s) {
            CHECK(retained_bytes == gb_geometry_allocation(s) &&
                  af_run_scaled(s, nullptr, 60) == 0);
            gb_geometry_state_destroy(&s);
        }
        CHECK(!live_allocs && !retained_bytes && t1.refs == 1);
    }

    for (size_t i = 0; i < rec_allocs; ++i) {
        CHECK(gb_geometry_state_create(&s, &in1, 1 << 24) == 0 &&
              af_run_scaled(s, nullptr, 60) == 0);
        struct gb_geometry_frame *old = gb_geometry_snapshot(s);
        arm_counted(i);
        CHECK(af_run_scaled(s, &in2, 55) == -ENOMEM);
        disarm_fault();
        struct gb_geometry_frame *same = gb_geometry_snapshot(s);
        CHECK(same == old && retained_bytes == gb_geometry_allocation(s));
        gb_geometry_frame_release(same);
        CHECK(af_run_scaled(s, &in2, 55) == 0);
        gb_geometry_frame_release(old);
        gb_geometry_state_destroy(&s);
        CHECK(!live_allocs && !retained_bytes && t1.refs == 1 && t2.refs == 1);
    }

    for (size_t i = 0; i < patch_allocs; ++i) {
        CHECK(gb_geometry_state_create(&s, &in1, 1 << 24) == 0 &&
              af_run_scaled(s, nullptr, 60) == 0);
        struct gb_geometry_frame *old = gb_geometry_snapshot(s);
        CHECK(gb_geometry_patch_leaf_invalidate(s, 10, &m52) == 0);
        arm_counted(i);
        CHECK(gb_geometry_commit_patches(s, 300, 32, 160) == -ENOMEM);
        disarm_fault();
        struct gb_geometry_frame *same = gb_geometry_snapshot(s);
        CHECK(same == old && retained_bytes == gb_geometry_allocation(s));
        gb_geometry_frame_release(same);
        CHECK(gb_geometry_commit_patches(s, 300, 32, 160) == 0);
        gb_geometry_frame_release(old);
        gb_geometry_state_destroy(&s);
        CHECK(!live_allocs && !retained_bytes && t1.refs == 1);
    }

    /* 2. OOM fault injection on gb_paint_prepare_reclaim with sp120 regions + follower box
     * overrides */
    track_enabled = false;
    CHECK(gb_geometry_state_create(&s, &in1, 1 << 24) == 0 && af_run_scaled(s, nullptr, 60) == 0);
    struct gb_geometry_frame *gf = gb_geometry_snapshot(s);
    gb_geometry_state_destroy(&s);

    struct gb_text_style ats = gb_text_style_default();
    uint32_t atsz = 0;
    CHECK(gb_text_profile_size(&ats, &atsz) == 0);
    uint8_t *atbuf = __real_malloc(atsz);
    CHECK(atbuf && gb_text_profile_write(&ats, atbuf, atsz, &atsz) == 0);
    struct af_paint_ctx pctx = {.refs = 1,
                                .rvis = gb_visual_style_default(),
                                .run = {.profile = {atbuf, atsz}, .identity = 9}};
    pctx.rvis.border_radius[0] = 4.0f;
    pctx.rvis.flags = GB_VISUAL_HAS_RADIUS;
    struct gb_paint_source psrc = {&pctx, afp_acq, afp_rel, afp_item, false, nullptr};
    track_enabled = true;
    arm_counted(SIZE_MAX);
    struct gb_paint_frame *pf = nullptr;
    CHECK(gb_paint_prepare_reclaim(gf, &psrc, 1, 1, 160, 1 << 20, nullptr, &pf, nullptr) == 0 &&
          retained_bytes == gb_paint_frame_allocation(pf));
    size_t paint_allocs = wrap_calls;
    disarm_fault();
    for (size_t i = 0; i < paint_allocs; ++i) {
        struct gb_paint_frame *old = pf;
        size_t orig = retained_bytes;
        arm_counted(i);
        CHECK(gb_paint_prepare_reclaim(gf, &psrc, 1, 2, 160, 1 << 20, nullptr, &pf, nullptr) ==
                  -ENOMEM &&
              pf == old && retained_bytes == orig);
        disarm_fault();
    }
    gb_paint_frame_release(pf);
    CHECK(!live_allocs && !retained_bytes && pctx.refs == 1);
    track_enabled = false;
    __real_free(atbuf);
    gb_geometry_frame_release(gf);
    CHECK(t1.refs == 1);

    /* 3. OOM fault injection across unified % + explicit multi-track GRID initial solve,
     *    live reconciliation & commit_patches */
    struct af_tree g1, g2;
    memset(&g1, 0, sizeof(g1));
    g1.refs = 1;
    g1.count = 5;
    for (uint32_t i = 0; i < g1.count; ++i) {
        g1.styles[i].style = gb_box_style_default();
        g1.profiles[i] = i;
    }
    g1.sources[0] = 50;
    g1.kinds[0] = GB_VIEW_GRID;
    g1.styles[0].style.ext_tag = GB_BOX_EXT_MAGIC;
    g1.styles[0].ext.col_count = 4;
    g1.styles[0].ext.cols[0] = (struct gb_grid_track){40.0, GB_GRID_PX, 0};
    g1.styles[0].ext.cols[1] = (struct gb_grid_track){25.0, GB_GRID_PERCENT, 0};
    g1.styles[0].ext.cols[2] = (struct gb_grid_track){1.0, GB_GRID_FR, 0};
    g1.styles[0].ext.cols[3] = (struct gb_grid_track){2.0, GB_GRID_FR, 0};
    for (uint32_t i = 1; i < 5; ++i) {
        g1.sources[i] = 50 + i;
        g1.parents[i] = i;
        g1.kinds[i] = (i == 2) ? GB_VIEW_TEXT : GB_VIEW_ROW;
        if (i == 1) {
            g1.styles[i].style.lengths[GB_BOX_WIDTH] = 50.0;
            g1.styles[i].style.units =
                (g1.styles[i].style.units & ~UINT64_C(7)) | (uint64_t)GB_BOX_PERCENT;
        }
        g1.children[i - 1] = i;
    }
    g1.offsets[0] = 0;
    for (uint32_t i = 1; i <= 5; ++i)
        g1.offsets[i] = 4;
    struct gb_layout_input gin1 = {.count = g1.count,
                                   .sources = g1.sources,
                                   .parents = g1.parents,
                                   .offsets = g1.offsets,
                                   .children = g1.children,
                                   .profiles = g1.profiles,
                                   .kinds = g1.kinds,
                                   .owner = &g1,
                                   .style = af_style,
                                   .acquire = af_acq,
                                   .release = af_rel};
    g2 = g1;
    g2.refs = 1;
    g2.count = 6;
    g2.styles[5].style = gb_box_style_default();
    g2.profiles[5] = 5;
    g2.sources[5] = 55;
    g2.parents[5] = 5;
    g2.kinds[5] = GB_VIEW_TEXT;
    g2.children[4] = 5;
    for (uint32_t i = 1; i <= 6; ++i)
        g2.offsets[i] = 5;
    struct gb_layout_input gin2 = gin1;
    gin2.count = g2.count;
    gin2.sources = g2.sources;
    gin2.parents = g2.parents;
    gin2.offsets = g2.offsets;
    gin2.children = g2.children;
    gin2.profiles = g2.profiles;
    gin2.kinds = g2.kinds;
    gin2.owner = &g2;

    tracker_reset();
    track_enabled = true;
    arm_counted(SIZE_MAX);
    CHECK(gb_geometry_state_create(&s, &gin1, 1 << 24) == 0 && af_run_scaled(s, nullptr, 60) == 0);
    CHECK(retained_bytes == gb_geometry_allocation(s) &&
          peak_bytes == gb_geometry_peak_allocation(s));
    size_t grid_init_allocs = wrap_calls;
    arm_counted(SIZE_MAX);
    CHECK(af_run_scaled(s, &gin2, 55) == 0);
    size_t grid_rec_allocs = wrap_calls;
    disarm_fault();
    gb_geometry_state_destroy(&s);
    CHECK(!live_allocs && !retained_bytes && g1.refs == 1 && g2.refs == 1);

    for (size_t i = 0; i < grid_init_allocs; ++i) {
        arm_counted(i);
        int r = gb_geometry_state_create(&s, &gin1, 1 << 24);
        if (!r)
            r = af_run_scaled(s, nullptr, 60);
        CHECK(r == -ENOMEM && (!s || !gb_geometry_snapshot(s)));
        disarm_fault();
        if (s) {
            CHECK(retained_bytes == gb_geometry_allocation(s) &&
                  af_run_scaled(s, nullptr, 60) == 0);
            gb_geometry_state_destroy(&s);
        }
        CHECK(!live_allocs && !retained_bytes && g1.refs == 1);
    }
    for (size_t i = 0; i < grid_rec_allocs; ++i) {
        CHECK(gb_geometry_state_create(&s, &gin1, 1 << 24) == 0 &&
              af_run_scaled(s, nullptr, 60) == 0);
        struct gb_geometry_frame *old = gb_geometry_snapshot(s);
        arm_counted(i);
        CHECK(af_run_scaled(s, &gin2, 55) == -ENOMEM);
        disarm_fault();
        struct gb_geometry_frame *same = gb_geometry_snapshot(s);
        CHECK(same == old && retained_bytes == gb_geometry_allocation(s));
        gb_geometry_frame_release(same);
        CHECK(af_run_scaled(s, &gin2, 55) == 0);
        gb_geometry_frame_release(old);
        gb_geometry_state_destroy(&s);
        CHECK(!live_allocs && !retained_bytes && g1.refs == 1 && g2.refs == 1);
    }
    track_enabled = false;

    printf("native layout scene faults: %zu init, %zu reconcile, %zu patch, %zu "
           "paint-region/override, %zu grid-init, %zu grid-reconcile OOM points passed\n",
           init_allocs, rec_allocs, patch_allocs, paint_allocs, grid_init_allocs, grid_rec_allocs);
}

int main(void)
{
    test_box_fault();
    test_box_tree_fault();
    test_geometry_fault();
    test_view_fault();
    test_styles_fault();
    test_typography_fault();
    test_paint_fault();
    test_hit_fault();
    test_scene_image_fault();
    test_arena_fault();
    test_pixel_asset_and_directory_fault();
    test_model_image_fault();
    test_native_layout_scene_fault();
    return 0;
}
