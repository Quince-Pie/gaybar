#include "capture.h"
#include "protocol.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct gb_gpu_capture_pool {
    size_t bytes, limit, refs;
};
struct table {
    size_t refs;
    int fd;
    uint32_t bytes;
};
struct gb_gpu_piece {
    struct gb_gpu_piece *next;
    struct table *table;
    uint8_t *bytes;
    uint32_t length, capacity;
};
struct gb_gpu_batch {
    struct gb_gpu_capture_pool *pool;
    struct gb_gpu_piece *first, *last;
    size_t refs;
};
struct gb_gpu_capture {
    struct gb_gpu_capture_pool *pool;
    struct gb_gpu_batch *building, *latest;
    struct table *active, *used;
    uint64_t generation;
    uint32_t packet_bytes;
    int error, published_error;
};
static void *alloc_ptr(struct gb_gpu_capture_pool *p, size_t n, int *err)
{
    if (n > p->limit - p->bytes) {
        *err = -ENOSPC;
        return nullptr;
    }
    void *m = malloc(n);
    if (!m) {
        *err = -ENOMEM;
        return nullptr;
    }
    p->bytes += n;
    *err = 0;
    return m;
}
static void release_table(struct gb_gpu_capture_pool *p, struct table *t)
{
    if (t && !--t->refs) {
        (void)close(t->fd);
        p->bytes -= sizeof(*t);
        free(t);
    }
}
int gb_gpu_capture_pool_create(struct gb_gpu_capture_pool **out, size_t budget)
{
    if (!out)
        return -EINVAL;
    if (budget < sizeof(struct gb_gpu_capture_pool))
        return -ENOSPC;
    struct gb_gpu_capture_pool *p = malloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    *p = (struct gb_gpu_capture_pool){sizeof(*p), budget, 1};
    *out = p;
    return 0;
}
void gb_gpu_capture_pool_release(struct gb_gpu_capture_pool *p)
{
    if (p && !--p->refs)
        free(p);
}
size_t gb_gpu_capture_pool_bytes(const struct gb_gpu_capture_pool *p)
{
    return p ? p->bytes : 0;
}
int gb_gpu_capture_create(struct gb_gpu_capture **out, struct gb_gpu_capture_pool *p, uint32_t cap)
{
    if (!out || !p || cap < GB_GPU_PACKET_HEADER + 16)
        return -EINVAL;
    int r = 0;
    struct gb_gpu_capture *c = alloc_ptr(p, sizeof(struct gb_gpu_capture), &r);
    if (!c)
        return r;
    *c = (struct gb_gpu_capture){.pool = p, .packet_bytes = cap};
    ++p->refs;
    *out = c;
    return 0;
}
void gb_gpu_batch_release(struct gb_gpu_batch *b)
{
    if (!b || --b->refs)
        return;
    struct gb_gpu_capture_pool *p = b->pool;
    while (b->first) {
        struct gb_gpu_piece *v = b->first;
        b->first = v->next;
        release_table(p, v->table);
        p->bytes -= sizeof(*v) + v->capacity;
        free(v->bytes);
        free(v);
    }
    p->bytes -= sizeof(*b);
    free(b);
    gb_gpu_capture_pool_release(p);
}
void gb_gpu_capture_destroy(struct gb_gpu_capture **owner)
{
    if (!owner || !*owner)
        return;
    struct gb_gpu_capture *c = *owner;
    struct gb_gpu_capture_pool *p = c->pool;
    release_table(p, c->active);
    gb_gpu_batch_release(c->building);
    gb_gpu_batch_release(c->latest);
    p->bytes -= sizeof(*c);
    free(c);
    *owner = nullptr;
    gb_gpu_capture_pool_release(p);
}
void gb_gpu_capture_table(struct gb_gpu_capture *c, int fd, uint32_t bytes)
{
    if (!c) {
        if (fd >= 0)
            (void)close(fd);
        return;
    }
    release_table(c->pool, c->active);
    c->active = nullptr;
    int r = fd < 0 || bytes % 16 ? -EPROTO : 0;
    struct table *tbl = r ? nullptr : alloc_ptr(c->pool, sizeof(struct table), &r);
    if (!tbl) {
        if (fd >= 0)
            (void)close(fd);
        if (!c->error)
            c->error = r;
    } else {
        c->active = tbl;
        *c->active = (struct table){1, fd, bytes};
    }
}
static int begin(struct gb_gpu_capture *c)
{
    if (c->building)
        return 0;
    int r = 0;
    struct gb_gpu_batch *b = alloc_ptr(c->pool, sizeof(*c->building), &r);
    if (!b)
        return r;
    c->building = b;
    *c->building = (struct gb_gpu_batch){.pool = c->pool, .refs = 1};
    ++c->pool->refs;
    return 0;
}
static int piece(struct gb_gpu_capture *c, struct table *table)
{
    int r = begin(c);
    if (r)
        return r;
    struct gb_gpu_piece *v = alloc_ptr(c->pool, sizeof(struct gb_gpu_piece), &r);
    if (!v)
        return r;
    *v = (struct gb_gpu_piece){.table = table, .length = GB_GPU_PACKET_HEADER};
    if (table)
        ++table->refs;
    if (c->building->last)
        c->building->last->next = v;
    else
        c->building->first = v;
    c->building->last = v;
    return 0;
}
static int append(struct gb_gpu_capture *c, uint32_t kind, const uint8_t *data, uint32_t size)
{
    bool switch_table = kind == GB_GPU_INDICES_EVENT && c->used != c->active;
    struct gb_gpu_piece *v = c->building ? c->building->last : nullptr;
    /* A generation always starts with a fresh worker table namespace. A
     * metadata-only first packet can introduce the table itself: moving the
     * table across a target or flags event does not change any index. */
    if (switch_table && !c->used && v && v->bytes && !v->table &&
        (uint64_t)v->length + 8 + size <= c->packet_bytes) {
        v->table = c->active;
        ++v->table->refs;
        gb_put_u32(v->bytes + 4, GB_GPU_TABLE);
        gb_put_u32(v->bytes + 8, v->table->bytes);
        c->used = c->active;
        switch_table = false;
    }
    if (!v || switch_table || (uint64_t)v->length + 8 + size > c->packet_bytes) {
        int r = piece(c, switch_table ? c->active : nullptr);
        if (r)
            return r;
        if (switch_table)
            c->used = c->active;
        v = c->building->last;
    }
    uint32_t needed = v->length + 8 + size;
    if (!v->bytes || needed > v->capacity) {
        uint32_t capacity = v->capacity ? v->capacity : 256;
        if (capacity > c->packet_bytes)
            capacity = c->packet_bytes;
        while (capacity < needed)
            capacity = capacity > c->packet_bytes / 2 ? c->packet_bytes : capacity * 2;
        if (capacity > c->pool->limit - c->pool->bytes)
            capacity = needed;
        int r = 0;
        uint8_t *m = alloc_ptr(c->pool, capacity, &r);
        if (!m)
            return r;
        if (v->bytes)
            memcpy(m, v->bytes, v->length);
        else {
            gb_put_u32(m, GB_GPU_RECORDS);
            gb_put_u32(m + 4, v->table ? GB_GPU_TABLE : 0);
            gb_put_u32(m + 8, v->table ? v->table->bytes : 0);
        }
        free(v->bytes);
        c->pool->bytes -= v->capacity;
        v->bytes = m;
        v->capacity = capacity;
    }
    gb_put_u32(v->bytes + v->length, kind);
    gb_put_u32(v->bytes + v->length + 4, size);
    if (size)
        memcpy(v->bytes + v->length + 8, data, size);
    v->length = needed;
    return 0;
}
void gb_gpu_capture_event(struct gb_gpu_capture *c, uint32_t kind, const void *data, size_t bytes)
{
    if (!c || c->error)
        return;
    if ((bytes && !data) || (kind == GB_GPU_DEVICE_EVENT    ? bytes != sizeof(dev_t)
                             : kind == GB_GPU_FLAGS_EVENT   ? bytes != 4
                             : kind == GB_GPU_TRANCHE_EVENT ? bytes != 0
                             : kind == GB_GPU_INDICES_EVENT ? bytes % 2 || !c->active
                                                            : true)) {
        c->error = -EPROTO;
        return;
    }
    const uint8_t *at = data;
    uint32_t max = (c->packet_bytes - GB_GPU_PACKET_HEADER - 8) & ~1u;
    do {
        uint32_t n = bytes > max ? max : (uint32_t)bytes;
        c->error = append(c, kind, at, n);
        if (c->error)
            return;
        if (n)
            at += n;
        bytes -= n;
    } while (bytes);
}
void gb_gpu_capture_done(struct gb_gpu_capture *c)
{
    if (!c)
        return;
    if (c->generation == UINT64_MAX)
        c->error = -EOVERFLOW;
    else
        ++c->generation;
    if (!c->error && (!c->building || !c->building->first))
        c->error = -EPROTO;
    if (!c->error) {
        struct gb_gpu_piece *f = c->building->first, *l = c->building->last;
        gb_put_u32(f->bytes + 4, gb_get_u32(f->bytes + 4) | GB_GPU_FIRST);
        gb_put_u32(l->bytes + 4, gb_get_u32(l->bytes + 4) | GB_GPU_LAST);
        gb_gpu_batch_release(c->latest);
        c->latest = c->building;
        c->building = nullptr;
    }
    gb_gpu_batch_release(c->building);
    c->building = nullptr;
    c->used = nullptr;
    c->published_error = c->error;
    c->error = 0;
}
uint64_t gb_gpu_capture_generation(const struct gb_gpu_capture *c)
{
    return c ? c->generation : 0;
}
int gb_gpu_capture_error(const struct gb_gpu_capture *c)
{
    return c ? c->published_error : -EINVAL;
}
struct gb_gpu_batch *gb_gpu_capture_latest(const struct gb_gpu_capture *c)
{
    if (!c || !c->latest || c->published_error)
        return nullptr;
    if (c->latest->refs == SIZE_MAX)
        abort();
    ++c->latest->refs;
    return c->latest;
}
const struct gb_gpu_piece *gb_gpu_batch_first(const struct gb_gpu_batch *b)
{
    return b ? b->first : nullptr;
}
const struct gb_gpu_piece *gb_gpu_piece_next(const struct gb_gpu_piece *p)
{
    return p ? p->next : nullptr;
}
struct gb_gpu_piece_view gb_gpu_piece_view(const struct gb_gpu_piece *p)
{
    return p ? (struct gb_gpu_piece_view){p->bytes, p->length, p->table ? p->table->fd : -1}
             : (struct gb_gpu_piece_view){.table_fd = -1};
}
