#include "pixels.h"
#include "pixels_private.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct gb_pixel_pool {
    size_t references, bytes, peak, limit;
    uint32_t files, file_limit;
    void (*notify)(void *);
    void *notify_context;
};
static void pool_notify(struct gb_pixel_pool *p)
{
    if (p->notify)
        p->notify(p->notify_context);
}
int gb_pixel_pool_observe(struct gb_pixel_pool *p, void (*notify)(void *), void *context)
{
    if (!p)
        return -EINVAL;
    p->notify = notify;
    p->notify_context = context;
    pool_notify(p);
    return 0;
}
struct gb_pixel_asset {
    struct gb_pixel_pool *pool;
    struct gb_pixel_family family;
    size_t charge;
    union {
        size_t received, references;
    } state;
    int fd;
    bool complete;
};
static int fail(struct gb_pixel_error *error, int code)
{
    if (error)
        *error = (struct gb_pixel_error){code, 0, UINT32_MAX};
    return code;
}
int gb_pixel_pool_create(struct gb_pixel_pool **out, size_t bytes, uint32_t files)
{
    if (!out || !files)
        return -EINVAL;
    if (bytes < sizeof(struct gb_pixel_pool))
        return -ENOSPC;
    struct gb_pixel_pool *p = malloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    *p = (struct gb_pixel_pool){.references = 1,
                                .bytes = sizeof(*p),
                                .peak = sizeof(*p),
                                .limit = bytes,
                                .file_limit = files};
    *out = p;
    return 0;
}
void gb_pixel_pool_release(struct gb_pixel_pool *p)
{
    if (p && !--p->references)
        free(p);
}
struct gb_pixel_pool_usage gb_pixel_pool_usage(const struct gb_pixel_pool *p)
{
    return p ? (struct gb_pixel_pool_usage){p->bytes, p->peak, p->limit, p->files, p->file_limit}
             : (struct gb_pixel_pool_usage){};
}
int gb_pixel_pool_set_limit(struct gb_pixel_pool *p, size_t bytes)
{
    if (!p)
        return -EINVAL;
    if (bytes < p->bytes)
        return -ENOSPC;
    p->limit = bytes;
    pool_notify(p);
    return 0;
}
void *gb_pixel_pool_allocate(struct gb_pixel_pool *p, size_t bytes, int *error)
{
    if (!p || !bytes || !error) {
        if (error)
            *error = -EINVAL;
        return nullptr;
    }
    if (bytes > p->limit - p->bytes) {
        *error = -ENOSPC;
        return nullptr;
    }
    void *memory = malloc(bytes);
    if (!memory) {
        *error = -ENOMEM;
        return nullptr;
    }
    p->bytes += bytes;
    ++p->references;
    if (p->bytes > p->peak)
        p->peak = p->bytes;
    pool_notify(p);
    *error = 0;
    return memory;
}
void gb_pixel_pool_deallocate(struct gb_pixel_pool *p, void *memory, size_t bytes)
{
    if (!memory)
        return;
    if (!p || !bytes || bytes > p->bytes - sizeof(*p))
        abort();
    p->bytes -= bytes;
    free(memory);
    pool_notify(p);
    gb_pixel_pool_release(p);
}
bool gb_pixel_asset_in_pool(const struct gb_pixel_asset *a, const struct gb_pixel_pool *pool)
{
    return a && a->pool == pool;
}
int gb_pixel_file_room(struct gb_pixel_pool *pool, uint64_t length, size_t *out)
{
    if (!pool || !out || length < GB_PIXELS_HEADER || length > SIZE_MAX || length > INT64_MAX)
        return -EINVAL;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((size_t)page & ((size_t)page - 1)))
        return -EINVAL;
    size_t rounded, charge;
    if (ckd_add(&rounded, (size_t)length, (size_t)page - 1))
        return -EOVERFLOW;
    rounded &= ~((size_t)page - 1);
    if (ckd_add(&charge, rounded, sizeof(struct gb_pixel_asset)))
        return -EOVERFLOW;
    if (charge > pool->limit - pool->bytes)
        return -ENOSPC;
    if (pool->files == pool->file_limit)
        return -EMFILE;
    *out = charge;
    return 0;
}
static int reserve(struct gb_pixel_pool *pool, uint64_t length, struct gb_pixel_asset **out)
{
    if (!out)
        return -EINVAL;
    size_t charge;
    int r = gb_pixel_file_room(pool, length, &charge);
    if (r)
        return r;
    struct gb_pixel_asset *a = calloc(1, sizeof(*a));
    if (!a)
        return -ENOMEM;
    *a = (struct gb_pixel_asset){
        .pool = pool, .family = {.length = (size_t)length}, .charge = charge, .fd = -1};
    ++pool->references;
    pool->bytes += charge;
    ++pool->files;
    if (pool->bytes > pool->peak)
        pool->peak = pool->bytes;
    pool_notify(pool);
    *out = a;
    return 0;
}
static void discard(struct gb_pixel_asset *a)
{
    if (!a)
        return;
    if (a->family.data)
        (void)munmap((void *)a->family.data, a->family.length);
    if (a->fd >= 0)
        (void)close(a->fd);
    struct gb_pixel_pool *p = a->pool;
    p->bytes -= a->charge;
    --p->files;
    free(a);
    pool_notify(p);
    gb_pixel_pool_release(p);
}
int gb_pixel_upload_begin(struct gb_pixel_pool *pool, uint64_t length, struct gb_pixel_asset **out)
{
    if (!out)
        return -EINVAL;
    struct gb_pixel_asset *a;
    int r = reserve(pool, length, &a);
    if (r)
        return r;
    a->fd = memfd_create("gaybar-pixels", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (a->fd < 0 || ftruncate(a->fd, (off_t)length) < 0) {
        r = -errno;
        goto error;
    }
    void *mapping = mmap(nullptr, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, 0);
    if (mapping == MAP_FAILED) {
        r = -errno;
        goto error;
    }
    a->family.data = mapping;
    *out = a;
    return 0;
error:
    discard(a);
    return r;
}
int gb_pixel_upload_plane(struct gb_pixel_pool *pool, uint32_t width, uint32_t height,
                          enum gb_pixel_order order, struct gb_pixel_asset **upload, void **pixels)
{
    if (!width || !height || !upload || !pixels || !gb_pixel_canonical(order))
        return -EINVAL;
    const uint32_t offset = GB_PIXELS_HEADER + GB_PIXELS_RECORD;
    uint64_t length;
    if (ckd_mul(&length, (uint64_t)width * height, gb_pixel_size(order)) ||
        ckd_add(&length, length, offset))
        return -EOVERFLOW;
    struct gb_pixel_asset *a;
    int r = gb_pixel_upload_begin(pool, length, &a);
    if (r)
        return r;
    uint8_t *p = (uint8_t *)a->family.data;
    gb_put_u32(p, GB_PIXELS_MAGIC);
    gb_put_u32(p + 4, order);
    gb_put_u64(p + 8, length);
    gb_put_u32(p + 16, 1);
    gb_put_u32(p + GB_PIXELS_HEADER, width);
    gb_put_u32(p + GB_PIXELS_HEADER + 4, height);
    gb_put_u64(p + GB_PIXELS_HEADER + 8, offset);
    /* A fresh memfd supplies zero reserved bytes and source ordinal zero. */
    static_assert((GB_PIXELS_HEADER + GB_PIXELS_RECORD) % alignof(uint32_t) == 0);
    a->state.received = (size_t)length;
    *pixels = p + offset;
    *upload = a;
    return 0;
}
int gb_pixel_upload_append(struct gb_pixel_asset *a, struct gb_bytes bytes)
{
    if (!a || a->complete || !bytes.data || !bytes.length)
        return -EINVAL;
    if (bytes.length > a->family.length - a->state.received)
        return -EMSGSIZE;
    uint8_t *destination = (uint8_t *)a->family.data;
    if (a->state.received < GB_PIXELS_HEADER) {
        uint32_t n = GB_PIXELS_HEADER - (uint32_t)a->state.received;
        if (n > bytes.length)
            n = bytes.length;
        memcpy(destination + a->state.received, bytes.data, n);
        a->state.received += n;
        bytes.data += n;
        bytes.length -= n;
        if (a->state.received == GB_PIXELS_HEADER) {
            uint32_t count = gb_get_u32(destination + 16);
            uint64_t start = GB_PIXELS_HEADER + (uint64_t)count * GB_PIXELS_RECORD;
            /* Only establish safe work placement here. The complete directory
             * still validates before sealing. Invalid headers remain private
             * raw uploads and fail at that same final boundary. */
            if (gb_get_u32(destination) == GB_PIXELS_MAGIC &&
                gb_get_u32(destination + 4) == GB_PIXELS_ARGB8 &&
                gb_get_u64(destination + 8) == a->family.length && count &&
                start <= a->family.length && !((a->family.length - start) % 4)) {
                a->family.count = count;
                a->family.order = GB_PIXELS_ARGB8;
            }
        }
    }
    if (a->family.order == GB_PIXELS_ARGB8) {
        size_t start = GB_PIXELS_HEADER + (size_t)a->family.count * GB_PIXELS_RECORD;
        if (a->state.received < start) {
            size_t available = start - a->state.received;
            uint32_t n = available > bytes.length ? bytes.length : (uint32_t)available;
            memcpy(destination + a->state.received, bytes.data, n);
            a->state.received += n;
            bytes.data += n;
            bytes.length -= n;
        }
        size_t at = a->state.received;
        uint32_t n = bytes.length;
        while (n && (at % 4)) {
            destination[(at & ~(size_t)3) + ((at + 3) % 4)] = *bytes.data++;
            ++at;
            --n;
        }
        while (n >= 4) {
            destination[at] = bytes.data[1];
            destination[at + 1] = bytes.data[2];
            destination[at + 2] = bytes.data[3];
            destination[at + 3] = bytes.data[0];
            at += 4;
            bytes.data += 4;
            n -= 4;
        }
        while (n) {
            destination[(at & ~(size_t)3) + ((at + 3) % 4)] = *bytes.data++;
            ++at;
            --n;
        }
        a->state.received = at;
    } else {
        memcpy(destination + a->state.received, bytes.data, bytes.length);
        a->state.received += bytes.length;
    }
    return 0;
}
void gb_pixel_upload_abort(struct gb_pixel_asset **upload)
{
    if (!upload || !*upload)
        return;
    if ((*upload)->complete)
        abort();
    discard(*upload);
    *upload = nullptr;
}
static int map_readonly(struct gb_pixel_asset *a, const struct gb_pixel_family *prepared,
                        struct gb_pixel_error *error)
{
    void *mapping = mmap(nullptr, a->family.length, PROT_READ, MAP_SHARED, a->fd, 0);
    if (mapping == MAP_FAILED)
        return fail(error, -errno);
    a->family.data = mapping;
    struct gb_pixel_family family;
    if (prepared) {
        family = *prepared;
        family.data = mapping;
    } else {
        int r = gb_pixels_open(&family, mapping, a->family.length, error);
        if (r)
            return r;
    }
    if (!gb_pixel_canonical(family.order))
        return fail(error, -EPROTO);
    a->family = family;
    a->complete = true;
    a->state.references = 1;
    return 0;
}
int gb_pixel_upload_finish(struct gb_pixel_asset **upload, struct gb_pixel_asset **out,
                           struct gb_pixel_error *error)
{
    if (!upload || !*upload || !out || upload == out || (*upload)->complete)
        return fail(error, -EINVAL);
    struct gb_pixel_asset *a = *upload;
    if (a->state.received != a->family.length)
        return fail(error, -EINPROGRESS);
    *upload = nullptr;
    struct gb_pixel_family family;
    int r = gb_pixels_open(&family, a->family.data, a->family.length, error);
    if (r)
        goto done;
    if (family.order == GB_PIXELS_ARGB8) {
        uint8_t *p = (uint8_t *)family.data;
        gb_put_u32(p + 4, GB_PIXELS_RGBA8);
        family.order = GB_PIXELS_RGBA8;
    }
    if (munmap((void *)a->family.data, a->family.length) < 0) {
        r = fail(error, -errno);
        goto done;
    }
    a->family.data = nullptr;
    if (fcntl(a->fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        r = fail(error, -errno);
        goto done;
    }
    r = map_readonly(a, &family, error);
done:
    if (r)
        discard(a);
    else
        *out = a;
    return r;
}
static int map_asset(struct gb_pixel_pool *pool, int fd, struct gb_pixel_asset **out,
                     struct gb_pixel_error *error, bool trusted)
{
    if (!pool || fd < 0 || !out)
        return fail(error, -EINVAL);
    struct stat status;
    if (fstat(fd, &status) < 0)
        return fail(error, -errno);
    int seals = fcntl(fd, F_GET_SEALS),
        required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (seals < 0 || (seals & required) != required || status.st_size < GB_PIXELS_HEADER)
        return fail(error, -EPROTO);
    struct gb_pixel_asset *a;
    int r = reserve(pool, (uint64_t)status.st_size, &a);
    if (r)
        return fail(error, r);
    a->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (a->fd < 0)
        r = fail(error, -errno);
    else if (trusted) {
        void *mapping = mmap(nullptr, a->family.length, PROT_READ, MAP_SHARED, a->fd, 0);
        if (mapping == MAP_FAILED)
            r = fail(error, -errno);
        else {
            a->family.data = mapping;
            const uint8_t *p = mapping;
            uint32_t count = gb_get_u32(p + 16);
            enum gb_pixel_order order = (enum gb_pixel_order)gb_get_u32(p + 4);
            if (gb_get_u32(p) != GB_PIXELS_MAGIC || !gb_pixel_canonical(order) ||
                gb_get_u64(p + 8) != a->family.length || gb_get_u32(p + 20) || !count ||
                GB_PIXELS_HEADER + (uint64_t)count * (GB_PIXELS_RECORD + gb_pixel_size(order)) >
                    a->family.length)
                r = fail(error, -EPROTO);
            else {
                a->family.count = count;
                a->family.order = order;
                a->complete = true;
                a->state.references = 1;
                if (error)
                    *error = (struct gb_pixel_error){};
            }
        }
    } else
        r = map_readonly(a, nullptr, error);
    if (r)
        discard(a);
    else
        *out = a;
    return r;
}
int gb_pixel_asset_map(struct gb_pixel_pool *pool, int fd, struct gb_pixel_asset **out,
                       struct gb_pixel_error *error)
{
    return map_asset(pool, fd, out, error, false);
}
int gb_pixel_asset_map_trusted(struct gb_pixel_pool *pool, int fd, struct gb_pixel_asset **out,
                               struct gb_pixel_error *error)
{
    return map_asset(pool, fd, out, error, true);
}
void gb_pixel_asset_acquire(struct gb_pixel_asset *a)
{
    if (!a || !a->complete || a->state.references == SIZE_MAX)
        abort();
    ++a->state.references;
}
void gb_pixel_asset_release(struct gb_pixel_asset *a)
{
    if (!a)
        return;
    if (!a->complete)
        abort();
    if (!--a->state.references)
        discard(a);
}
const struct gb_pixel_family *gb_pixel_asset_family(const struct gb_pixel_asset *a)
{
    return a && a->complete ? &a->family : nullptr;
}
int gb_pixel_asset_fd(const struct gb_pixel_asset *a)
{
    return a && a->complete ? a->fd : -1;
}
size_t gb_pixel_asset_allocation(const struct gb_pixel_asset *a)
{
    return a ? a->charge : 0;
}
