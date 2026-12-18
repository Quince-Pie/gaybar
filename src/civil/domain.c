#include "domain.h"
#include "system/address_space.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unicode/uclean.h>

struct domain {
    _Atomic(const void *) owner;
    struct gb_civil_domain_stats stats;
};
struct block {
    alignas(max_align_t) const struct domain *owner;
    size_t size;
};
static_assert(sizeof(struct block) % alignof(max_align_t) == 0);
static struct domain domain;
static thread_local unsigned char domain_thread;

static struct domain *owned(const void *context)
{
    if (context != &domain ||
        atomic_load_explicit(&domain.owner, memory_order_acquire) != &domain_thread)
        _Exit(GB_CIVIL_DOMAIN_STATE_EXIT);
    return &domain;
}
static struct block *header(struct domain *d, void *pointer)
{
    struct block *b = (struct block *)pointer - 1;
    size_t bytes;
    if (b->owner != d || !d->stats.live_blocks || ckd_add(&bytes, b->size, sizeof(*b)) ||
        bytes > d->stats.live_bytes)
        _Exit(GB_CIVIL_DOMAIN_STATE_EXIT);
    return b;
}
static size_t admission(struct domain *d, size_t size, size_t previous)
{
    size_t bytes;
    if (ckd_add(&bytes, size, sizeof(struct block)) ||
        bytes > d->stats.limit - (d->stats.live_bytes - previous) ||
        d->stats.allocations == UINT64_MAX)
        _Exit(GB_CIVIL_DOMAIN_MEMORY_EXIT);
    ++d->stats.allocations;
    return bytes;
}
static void commit(struct domain *d, size_t bytes, size_t previous)
{
    d->stats.live_bytes = d->stats.live_bytes - previous + bytes;
    if (d->stats.live_bytes > d->stats.peak_bytes)
        d->stats.peak_bytes = d->stats.live_bytes;
}
static void *U_CALLCONV allocate(const void *context, size_t size)
{
    struct domain *d = owned(context);
    size_t bytes = admission(d, size, 0);
    struct block *b = malloc(bytes);
    if (!b || d->stats.live_blocks == SIZE_MAX)
        _Exit(GB_CIVIL_DOMAIN_MEMORY_EXIT);
    *b = (struct block){d, size};
    ++d->stats.live_blocks;
    commit(d, bytes, 0);
    return b + 1;
}
static void U_CALLCONV release(const void *context, void *pointer)
{
    struct domain *d = owned(context);
    if (!pointer)
        return;
    struct block *b = header(d, pointer);
    size_t bytes = b->size + sizeof(*b);
    d->stats.live_bytes -= bytes;
    --d->stats.live_blocks;
    free_sized(b, bytes);
}
static void *U_CALLCONV resize(const void *context, void *pointer, size_t size)
{
    if (!pointer)
        return allocate(context, size);
    if (!size) {
        release(context, pointer);
        return nullptr;
    }
    struct domain *d = owned(context);
    struct block *b = header(d, pointer);
    size_t previous = sizeof(*b) + b->size;
    size_t bytes = admission(d, size, previous);
    struct block *grown = realloc(b, bytes);
    if (!grown)
        _Exit(GB_CIVIL_DOMAIN_MEMORY_EXIT);
    *grown = (struct block){d, size};
    commit(d, bytes, previous);
    return grown + 1;
}
int gb_civil_domain_start(size_t bytes)
{
    if (bytes < sizeof(struct block))
        return -EINVAL;
    struct rlimit process;
    if (getrlimit(RLIMIT_AS, &process) < 0)
        return -errno;
    if (process.rlim_cur == RLIM_INFINITY || process.rlim_max == RLIM_INFINITY)
        return -EPERM;
    uint64_t mapped;
    int r = gb_address_space_current(&mapped);
    if (r)
        return r;
    if (mapped > process.rlim_cur)
        return -ENOSPC;
    const void *expected = nullptr;
    if (!atomic_compare_exchange_strong_explicit(&domain.owner, &expected, &domain_thread,
                                                 memory_order_acq_rel, memory_order_acquire))
        return expected == &domain_thread ? -EALREADY : -EXDEV;
    domain.stats = (struct gb_civil_domain_stats){.limit = bytes};
    UErrorCode status = U_ZERO_ERROR;
    u_setMemoryFunctions(&domain, allocate, resize, release, &status);
    /* Installation failure poisons this process. There is deliberately no
     * retry/reset path that might mix allocator ownership of ICU objects. */
    return U_FAILURE(status) ? -EIO : 0;
}
int gb_civil_domain_stats(struct gb_civil_domain_stats *out)
{
    if (!out)
        return -EINVAL;
    const void *owner = atomic_load_explicit(&domain.owner, memory_order_acquire);
    if (!owner)
        return -EINVAL;
    if (owner != &domain_thread)
        return -EXDEV;
    *out = domain.stats;
    return 0;
}
