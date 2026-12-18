#define _GNU_SOURCE
#include "broker/scopes_internal.h"
#include "reactor/dispatch.h"
#include "system/paths.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool deny_allocation;
static unsigned issued, cancels, retired, taken, released, adopted;
static int submit_error, cancel_error, adopt_error, take_error, last_fd;
static const char *root_path = "/xdg/cache";
static void *controlled_calloc(size_t n, size_t bytes)
{
    return deny_allocation ? NULL : calloc(n, bytes);
}
#define calloc controlled_calloc
#include "broker/scopes.c"
#undef calloc
const char *gb_user_cache_root(bool *dot_cache)
{
    *dot_cache = false;
    return root_path;
}
static int submit(gb_ticket *out)
{
    *out = 0;
    if (submit_error)
        return submit_error;
    *out = ++issued;
    return 0;
}
int gb_reactor_openat2(struct gb_reactor *r, uint64_t owner, gb_source dir, const char *path,
                       const struct open_how *how, bool force_async, void *ctx, gb_ticket *out)
{
    (void)r;
    (void)owner;
    (void)dir;
    (void)path;
    (void)how;
    (void)force_async;
    (void)ctx;
    return submit(out);
}
int gb_reactor_mkdirat(struct gb_reactor *r, uint64_t owner, gb_source dir, const char *path,
                       uint32_t mode, void *ctx, gb_ticket *out)
{
    (void)r;
    (void)owner;
    (void)dir;
    (void)path;
    (void)mode;
    (void)ctx;
    return submit(out);
}
int gb_reactor_statx(struct gb_reactor *r, uint64_t owner, gb_source dir, const char *path,
                     uint32_t flags, uint32_t mask, struct statx *st, void *ctx, gb_ticket *out)
{
    (void)r;
    (void)owner;
    (void)dir;
    (void)path;
    (void)flags;
    (void)mask;
    (void)st;
    (void)ctx;
    return submit(out);
}
int gb_reactor_cancel(struct gb_reactor *r, uint64_t owner, gb_ticket t, void *ctx, gb_ticket *out)
{
    (void)r;
    (void)owner;
    (void)t;
    (void)ctx;
    *out = 0;
    ++cancels;
    if (cancel_error)
        return cancel_error;
    return submit(out);
}
int gb_reactor_retire(struct gb_reactor *r, uint64_t owner, gb_ticket t)
{
    (void)r;
    (void)owner;
    assert(t);
    ++retired;
    return 0;
}
int gb_reactor_take_descriptor(struct gb_reactor *r, uint64_t owner, gb_ticket t, int *fd)
{
    (void)r;
    (void)owner;
    assert(t);
    ++taken;
    *fd = open("/", O_DIRECTORY | O_CLOEXEC);
    last_fd = *fd;
    return *fd < 0 ? -errno : 0;
}
int gb_reactor_source_adopt(struct gb_reactor *r, uint64_t owner, int fd, gb_source *source)
{
    (void)r;
    (void)owner;
    ++adopted;
    if (adopt_error)
        return adopt_error;
    *source = (gb_source)(unsigned)fd + 1;
    return 0;
}
int gb_reactor_source_release(struct gb_reactor *r, uint64_t owner, gb_source source)
{
    (void)r;
    (void)owner;
    ++released;
    return close((int)source - 1) ? -errno : 0;
}
int gb_reactor_source_take(struct gb_reactor *r, uint64_t owner, gb_source source, int *fd)
{
    (void)r;
    (void)owner;
    if (take_error)
        return take_error;
    *fd = (int)source - 1;
    return 0;
}
static void complete(struct gb_scopes *r, gb_ticket t, int result)
{
    struct gb_io_event e = {
        .owner = r->cache->epoch, .ticket = t, .context = r->cache, .result = result};
    assert(cache_completion(r->cache, &e) == 0);
}
static void init(struct gb_scopes *r, struct gb_epoch_allocator *epochs)
{
    memset(r, 0, sizeof(*r));
    gb_epoch_init(epochs, 41);
    r->owner = &scope_owner;
    r->options.epochs = epochs;
    r->options.metadata_bytes = 65536;
    r->allocation = 311;
    r->options.backend.cache_directory = -1;
    issued = cancels = retired = taken = released = adopted = 0;
    cancel_error = submit_error = adopt_error = take_error = 0;
    last_fd = -1;
}
int main(void)
{
    struct gb_scopes r;
    struct gb_epoch_allocator epochs;
    uint64_t now = 1000000000;
    init(&r, &epochs);
    size_t bytes = sizeof(struct cache_request) + strlen(root_path) + 1;
    r.options.metadata_bytes = r.allocation + bytes - 1;
    assert(prepare_cache(&r) == -ENOSPC && !r.cache && r.allocation == 311);
    ++r.options.metadata_bytes;
    deny_allocation = true;
    assert(prepare_cache(&r) == -ENOMEM && !r.cache && r.allocation == 311);
    deny_allocation = false;
    submit_error = -ENOSPC;
    assert(prepare_cache(&r) == -ENOSPC && !cache_pending(&r));
    assert(!release_unused_cache_request(&r, now) && !r.cache && r.allocation == 311);
    init(&r, &epochs);
    assert(prepare_cache(&r) == -EINPROGRESS && r.allocation == 311 + bytes);
    assert(prepare_cache(&r) == -EINPROGRESS && issued == 1);
    struct gb_io_event e = {.owner = 42, .ticket = r.cache->target, .result = 99};
    assert(cache_completion(r.cache, &e) == -ESTALE && !taken && !retired);
    e.owner = 41;
    e.flags = IORING_CQE_F_MORE;
    assert(cache_completion(r.cache, &e) == -ESTALE && !taken && !retired);
    e.flags = 0;
    e.ticket = 12345;
    assert(cache_completion(r.cache, &e) == -ESTALE && !taken && !retired);
    gb_ticket target = r.cache->target;
    struct scope_instance other = {.deadline = 9'000'000'000};
    uint64_t upper = 8'000'000'000, deadline = 0;
    const unsigned backoff[] = {1, 2, 4, 8, 16, 32, 64, 64};
    const int failures[] = {-ENOSPC, -EAGAIN, -ENOMEM, -EOVERFLOW};
    for (unsigned i = 0; i < 8; ++i) {
        cancel_error = failures[i % 4];
        assert(!release_unused_cache_request(&r, now));
        assert(r.cache->target == target && !r.cache->cancel && cancels == i + 1);
        if (!i)
            r.starts.head = &other; /* An independent start arrives during backoff. */
        assert(prepare_cache(&r) == -EINPROGRESS);
        assert(!gb_scopes_wait_deadline(&r, upper, &deadline));
        assert(deadline == now + backoff[i] * UINT64_C(1000000));
        assert(!release_unused_cache_request(&r, deadline - 1) && cancels == i + 1);
        now = deadline;
    }
    cancel_error = 0;
    assert(!release_unused_cache_request(&r, now) && r.cache->cancel && cancels == 9);
    complete(&r, r.cache->cancel, -EALREADY);
    for (unsigned i = 0; i < 32; ++i) {
        assert(!release_unused_cache_request(&r, now + i) && !r.cache->cancel);
        assert(!gb_scopes_wait_deadline(&r, upper, &deadline) && deadline == upper);
    }
    assert(cancels == 9 && r.cache->target == target);
    complete(&r, target, -ECANCELED);
    assert(!release_unused_cache_request(&r, now) && !r.cache && r.allocation == 311);
    assert(prepare_cache(&r) == -EINPROGRESS);
    r.starts.head = NULL;
    complete(&r, r.cache->target, -EACCES);
    assert(!release_unused_cache_request(&r, now) && !r.cache);
    puts(
        "PASS one accepted cancel, 32 subsequent turns with cancel-CQE first, bounded "
        "1/2/4/8/16/32/64/64 ms slot retries, real scopes_wait_deadline, new waiter retries fresh");
    init(&r, &epochs);
    assert(prepare_cache(&r) == -EINPROGRESS);
    target = r.cache->target;
    assert(!release_unused_cache_request(&r, now) && r.cache->cancel);
    gb_ticket control = r.cache->cancel;
    complete(&r, target, 64);
    assert(!taken && r.cache && r.cache->cancel == control);
    complete(&r, control, -ENOENT);
    assert(!release_unused_cache_request(&r, now) && !r.cache && r.allocation == 311 &&
           retired == 2);
    init(&r, &epochs);
    assert(prepare_cache(&r) == -EINPROGRESS);
    adopt_error = -ENOSPC;
    complete(&r, r.cache->target, 999);
    assert(r.cache->error == -ENOSPC && !r.cache->parent && adopted == 1 && taken == 1);
    errno = 0;
    assert(fcntl(last_fd, F_GETFD) < 0 && errno == EBADF);
    assert(!release_unused_cache_request(&r, now) && !r.cache && r.allocation == 311);
    for (unsigned j = 0; j < 4; ++j) {
        init(&r, &epochs);
        assert(prepare_cache(&r) == -EINPROGRESS);
        complete(&r, r.cache->target, 999); /* Base directory. */
        complete(&r, r.cache->target, 999); /* gaybar directory, descriptor now pinned. */
        r.cache->metadata = (struct statx){
            .stx_mask = STATX_MODE | STATX_UID, .stx_uid = geteuid(), .stx_mode = S_IFDIR | 0700};
        if (j == 0)
            r.cache->metadata.stx_uid++;
        if (j == 1)
            r.cache->metadata.stx_mode |= 0001;
        if (j == 2)
            r.cache->metadata.stx_mask &= ~STATX_UID;
        if (j == 3)
            r.cache->metadata.stx_mask &= ~STATX_MODE;
        complete(&r, r.cache->target, 0);
        assert(r.cache->error == -EPERM && r.options.backend.cache_directory < 0);
        assert(!release_unused_cache_request(&r, now) && released == 2 && !r.cache &&
               r.allocation == 311);
    }
    init(&r, &epochs);
    assert(prepare_cache(&r) == -EINPROGRESS);
    complete(&r, r.cache->target, 999);
    for (unsigned j = 0; j < 2; ++j) {
        complete(&r, r.cache->target, 999);
        r.cache->metadata = (struct statx){
            .stx_mask = STATX_MODE | STATX_UID, .stx_uid = geteuid(), .stx_mode = S_IFDIR | 0700};
        if (j)
            take_error = -EBUSY;
        complete(&r, r.cache->target, 0);
    }
    assert(r.cache->error == -EBUSY && r.cache->parent && r.options.backend.cache_directory < 0);
    assert(!release_unused_cache_request(&r, now) && released == 3 && !r.cache &&
           r.allocation == 311);
    printf("PASS target-before-cancel, stale/foreign/MORE, exact %zu-byte budget, calloc failure, "
           "submission/source-adoption/final-take failure, private permissions and requested statx "
           "masks\n",
           bytes);
}
