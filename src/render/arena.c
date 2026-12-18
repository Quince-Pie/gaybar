#include "arena.h"
#include "api.h"
#include "arena_plan.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct range {
    uint32_t offset, bytes;
    struct gb_pixel_extent **position; /* List link immediately after this free gap. */
};
struct gb_pixel_arena {
    const void *owner;
    int fd;
    size_t page;
    uint64_t bytes;
    struct range *free;
    struct gb_pixel_extent *first;
    uint32_t count, capacity, live;
    bool planning;
};
struct gb_pixel_slot {
    struct gb_pixel_extent extent; /* First member for direct directory-to-owner conversion. */
    struct gb_pixel_arena *arena;
    struct gb_pixel_extent **back;
    void *control;
    uint32_t width, height, stride;
};
static_assert(sizeof(struct range) == 16 && sizeof(struct gb_pixel_slot) == 64);
static thread_local unsigned char owner_cookie;
static int owned(const struct gb_pixel_arena *a)
{
    return !a ? -EINVAL : a->owner == &owner_cookie ? 0 : -EXDEV;
}
static int reserve(struct gb_pixel_arena *a, uint32_t count)
{
    if (count <= a->capacity)
        return 0;
    size_t bytes;
    if (ckd_mul(&bytes, count, sizeof(*a->free)))
        return -EOVERFLOW;
    void *p = realloc(a->free, bytes);
    if (!p)
        return -ENOMEM;
    a->free = p;
    a->capacity = count;
    return 0;
}
int gb_pixel_arena_create(struct gb_pixel_arena **out, uint64_t bytes)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (bytes < GB_RENDER_CONTROL + 4 || bytes > INT32_MAX)
        return -EINVAL;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return -ENOTSUP;
    struct gb_pixel_arena *a = calloc(1, sizeof(*a));
    if (!a)
        return -ENOMEM;
    *a = (struct gb_pixel_arena){
        .owner = &owner_cookie, .fd = -1, .page = (size_t)page, .bytes = bytes};
    int result = reserve(a, 2);
    if (result < 0)
        goto fail;
    a->fd = memfd_create("gaybar-pixels", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (a->fd < 0 || ftruncate(a->fd, (off_t)bytes) < 0 ||
        fcntl(a->fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) < 0) {
        result = -errno;
        goto fail;
    }
    a->free[0] = (struct range){0, (uint32_t)bytes, &a->first};
    a->count = 1;
    *out = a;
    return 0;
fail:
    if (a->fd >= 0)
        (void)close(a->fd);
    free(a->free);
    free(a);
    return result;
}
int gb_pixel_arena_fd(const struct gb_pixel_arena *a)
{
    int error = owned(a);
    return error < 0 ? error : a->fd;
}
int gb_pixel_arena_plan(struct gb_pixel_arena *a, uint64_t need, gb_pixel_available_fn available,
                        void *context, struct gb_pixel_window *out)
{
    int r = owned(a);
    if (r || !need || !available || !out)
        return r ? r : -EINVAL;
    if (a->planning)
        return -EDEADLK;
    a->planning = true;
    r = gb_pixel_extent_plan(a->first, (uint32_t)a->bytes, need, available, context, out);
    a->planning = false;
    return r;
}
int gb_pixel_allocate_cached(struct gb_pixel_arena *a, uint32_t width, uint32_t height, void *cache,
                             struct gb_pixel_slot **out, uint64_t *required_bytes)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int result = owned(a);
    if (result < 0)
        return result;
    if (a->planning)
        return -EDEADLK;
    uint64_t stride = ((uint64_t)width * 4 + 63) / 64 * 64, need;
    if (!width || !height || width > INT32_MAX || height > INT32_MAX || stride > INT32_MAX ||
        ckd_mul(&need, stride, height) || ckd_add(&need, need, GB_RENDER_CONTROL))
        return -EOVERFLOW;
    if (required_bytes)
        *required_bytes = need;
    if (need > a->bytes)
        return -ENOSPC;
    uint32_t chosen = UINT32_MAX;
    for (uint32_t i = 0; i < a->count; ++i)
        if (a->free[i].bytes >= need &&
            (chosen == UINT32_MAX || a->free[i].bytes < a->free[chosen].bytes))
            chosen = i;
    if (chosen == UINT32_MAX)
        return -ENOSPC;
    if (a->live > UINT32_MAX - 3)
        return -EOVERFLOW;
    /* Every live allocation can introduce at most one additional free range.
     * Reserve its future free bookkeeping before changing any ownership. */
    result = reserve(a, a->live + 3);
    if (result < 0)
        return result;
    struct gb_pixel_slot *slot = malloc(sizeof(*slot));
    if (!slot)
        return -ENOMEM;
    uint64_t rounded = (need + a->page - 1) / a->page * a->page;
    uint64_t size = rounded < a->free[chosen].bytes ? rounded : a->free[chosen].bytes;
    uint64_t offset = a->free[chosen].offset;
    void *control =
        mmap(nullptr, a->page, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, (off_t)offset);
    if (control == MAP_FAILED) {
        result = -errno;
        free(slot);
        return result;
    }
    struct gb_pixel_extent **position = a->free[chosen].position;
    *slot = (struct gb_pixel_slot){
        .arena = a,
        .extent = {*position, cache, (uint32_t)offset, (uint32_t)(offset + size)},
        .back = position,
        .control = control,
        .width = width,
        .height = height,
        .stride = (uint32_t)stride};
    /* The allocating gap supplies the insertion position without another
     * search. The following node's backlink names its enclosing slot. */
    if (slot->extent.next) {
        struct gb_pixel_slot *next = (struct gb_pixel_slot *)slot->extent.next;
        next->back = &slot->extent.next;
    }
    *position = &slot->extent;
    a->free[chosen].position = &slot->extent.next;
    gb_render_publish(control, 0);
    a->free[chosen].offset += (uint32_t)size;
    a->free[chosen].bytes -= (uint32_t)size;
    if (!a->free[chosen].bytes) {
        memmove(a->free + chosen, a->free + chosen + 1, (a->count - chosen - 1) * sizeof(*a->free));
        --a->count;
    }
    ++a->live;
    *out = slot;
    return 0;
}
int gb_pixel_allocate(struct gb_pixel_arena *a, uint32_t width, uint32_t height,
                      struct gb_pixel_slot **out)
{
    return gb_pixel_allocate_cached(a, width, height, nullptr, out, nullptr);
}
int gb_pixel_layout(const struct gb_pixel_slot *slot, struct gb_pixel_layout *layout)
{
    if (!slot || !layout)
        return -EINVAL;
    int result = owned(slot->arena);
    if (result < 0)
        return result;
    *layout = (struct gb_pixel_layout){slot->extent.begin, slot->extent.end - slot->extent.begin,
                                       slot->width,        slot->height,
                                       slot->stride,       slot->control};
    return 0;
}
int gb_pixel_free(struct gb_pixel_slot **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_pixel_slot *slot = *handle;
    if (!slot)
        return 0;
    struct gb_pixel_arena *a = slot->arena;
    int result = owned(a);
    if (result < 0)
        return result;
    if (a->planning)
        return -EDEADLK;
    if (munmap(slot->control, a->page) < 0)
        return -errno;
    uint32_t i = 0;
    while (i < a->count && a->free[i].offset < slot->extent.begin)
        ++i;
    struct range r = {slot->extent.begin, slot->extent.end - slot->extent.begin, slot->back};
    if (i && a->free[i - 1].offset + a->free[i - 1].bytes == r.offset) {
        --i;
        a->free[i].bytes += r.bytes;
    } else {
        memmove(a->free + i + 1, a->free + i, (a->count - i) * sizeof(*a->free));
        a->free[i] = r;
        ++a->count;
    }
    if (i + 1 < a->count && a->free[i].offset + a->free[i].bytes == a->free[i + 1].offset) {
        a->free[i].bytes += a->free[i + 1].bytes;
        memmove(a->free + i + 1, a->free + i + 2, (a->count - i - 2) * sizeof(*a->free));
        --a->count;
    }
    *slot->back = slot->extent.next;
    if (slot->extent.next) {
        struct gb_pixel_slot *next = (struct gb_pixel_slot *)slot->extent.next;
        next->back = slot->back;
    }
    if (fallocate(a->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)r.offset,
                  (off_t)r.bytes) < 0 &&
        !result)
        result = -errno;
    --a->live;
    free(slot);
    *handle = nullptr;
    return result;
}
int gb_pixel_arena_destroy(struct gb_pixel_arena **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_pixel_arena *a = *handle;
    if (!a)
        return 0;
    int result = owned(a);
    if (result < 0)
        return result;
    if (a->live)
        return -EBUSY;
    if (close(a->fd) < 0)
        result = -errno;
    free(a->free);
    free(a);
    *handle = nullptr;
    return result;
}
