#include "feedback.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static_assert(sizeof(dev_t) == 8 && sizeof(struct gb_gpu_pair) == 12);
struct pool {
    size_t bytes, peak, limit, refs;
};
struct gb_gpu_offer {
    struct pool *pool;
    size_t refs, count, capacity, pairs, pair_capacity;
    uint64_t revision;
    dev_t main;
    bool has_main;
    struct gb_gpu_tranche *tranches;
    struct gb_gpu_pair *formats;
};
struct gb_gpu_feedback {
    struct pool *pool;
    struct gb_gpu_offer *current, *next;
    const uint8_t *table;
    size_t mapping, table_charge, page;
    uint32_t rows, flags;
    dev_t device;
    unsigned fields;
    bool have_table, sampling;
    struct gb_gpu_batch_error error;
};
enum { DEVICE = 1, FLAGS = 2, INDICES = 4 };
static int charge(struct pool *p, size_t bytes)
{
    if (bytes > p->limit - p->bytes)
        return -ENOSPC;
    p->bytes += bytes;
    if (p->bytes > p->peak)
        p->peak = p->bytes;
    return 0;
}
static int allocate(struct pool *p, size_t bytes, void **out)
{
    int r = charge(p, bytes);
    if (r)
        return r;
    void *memory = malloc(bytes);
    if (!memory) {
        p->bytes -= bytes;
        return -ENOMEM;
    }
    *out = memory;
    return 0;
}
static void unref(struct pool *p)
{
    if (!--p->refs)
        free(p);
}
static int grow(struct pool *p, void *old, size_t count, size_t *capacity, size_t required,
                size_t unit, void **out)
{
    if (required <= *capacity) {
        *out = old;
        return 0;
    }
    size_t cap = *capacity ? *capacity : 4;
    while (cap < required) {
        if (cap > SIZE_MAX / 2) {
            cap = required;
            break;
        }
        cap *= 2;
    }
    size_t bytes;
    if (ckd_mul(&bytes, cap, unit) || bytes > p->limit - p->bytes) {
        cap = required;
        if (ckd_mul(&bytes, cap, unit))
            return -EOVERFLOW;
    }
    void *next;
    int r = allocate(p, bytes, &next);
    if (r)
        return r;
    if (count)
        memcpy(next, old, count * unit);
    free(old);
    p->bytes -= *capacity * unit;
    *capacity = cap;
    *out = next;
    return 0;
}
static int fail(struct gb_gpu_feedback *b, int code, size_t entry)
{
    if (!b->error.code)
        b->error = (struct gb_gpu_batch_error){code, b->next ? b->next->count : 0, entry};
    return b->error.code;
}
static int start(struct gb_gpu_feedback *b)
{
    if (!b)
        return -EINVAL;
    if (b->error.code || b->next)
        return b->error.code;
    void *m;
    int r = allocate(b->pool, sizeof(*b->next), &m);
    if (r)
        return fail(b, r, 0);
    b->next = m;
    *b->next = (struct gb_gpu_offer){.pool = b->pool, .refs = 1};
    ++b->pool->refs;
    return 0;
}
int gb_gpu_feedback_create(struct gb_gpu_feedback **out, size_t bytes)
{
    if (!out)
        return -EINVAL;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((size_t)page & ((size_t)page - 1)))
        return -EINVAL;
    size_t base = sizeof(struct pool) + sizeof(struct gb_gpu_feedback);
    if (bytes < base)
        return -ENOSPC;
    struct pool *p = malloc(sizeof(*p));
    struct gb_gpu_feedback *b = calloc(1, sizeof(*b));
    if (!p || !b) {
        free(b);
        free(p);
        return -ENOMEM;
    }
    *p = (struct pool){base, base, bytes, 1};
    b->pool = p;
    b->page = (size_t)page;
    *out = b;
    return 0;
}
static void forget_table(struct gb_gpu_feedback *b)
{
    if (b->table)
        (void)munmap((void *)b->table, b->mapping);
    b->pool->bytes -= b->table_charge;
    b->table = nullptr;
    b->mapping = b->table_charge = b->rows = 0;
    b->have_table = false;
}
int gb_gpu_feedback_sibling(struct gb_gpu_feedback **out, struct gb_gpu_feedback *owner)
{
    if (!out || !owner)
        return -EINVAL;
    void *m;
    int r = allocate(owner->pool, sizeof(*owner), &m);
    if (r)
        return r;
    struct gb_gpu_feedback *b = m;
    *b = (struct gb_gpu_feedback){.pool = owner->pool, .page = owner->page};
    ++b->pool->refs;
    *out = b;
    return 0;
}
int gb_gpu_feedback_storage(struct gb_gpu_feedback *owner, size_t bytes, void **out)
{
    return owner && out && bytes ? allocate(owner->pool, bytes, out) : -EINVAL;
}
void gb_gpu_feedback_free(struct gb_gpu_feedback *owner, void *p, size_t bytes)
{
    if (p) {
        free(p);
        owner->pool->bytes -= bytes;
    }
}
void gb_gpu_feedback_restart(struct gb_gpu_feedback *b)
{
    forget_table(b);
    gb_gpu_offer_release(b->next);
    b->next = nullptr;
    b->fields = 0;
    b->sampling = false;
    b->error = (struct gb_gpu_batch_error){};
}
void gb_gpu_feedback_destroy(struct gb_gpu_feedback **owner)
{
    if (!owner || !*owner)
        return;
    struct gb_gpu_feedback *b = *owner;
    forget_table(b);
    gb_gpu_offer_release(b->next);
    gb_gpu_offer_release(b->current);
    struct pool *p = b->pool;
    p->bytes -= sizeof(*b);
    free(b);
    *owner = nullptr;
    unref(p);
}
int gb_gpu_feedback_table(struct gb_gpu_feedback *b, int fd, uint32_t bytes)
{
    if (!b) {
        if (fd >= 0)
            (void)close(fd);
        return -EINVAL;
    }
    forget_table(b);
    int r = 0;
    struct stat st;
    if (fd < 0 || bytes % 16)
        r = -EPROTO;
    else if (fstat(fd, &st) < 0)
        r = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size < bytes)
        r = -EPROTO;
    /* Indices have exactly 16 bits. A larger legal file has no additional
     * addressable rows. Preserve its advertised geometry in the size check. */
    size_t map = bytes > UINT32_C(65536) * 16 ? UINT32_C(65536) * 16 : bytes;
    size_t cost = (map + b->page - 1) & ~(b->page - 1);
    if (!r && map && !(r = charge(b->pool, cost))) {
        void *p = mmap(nullptr, map, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            r = -errno;
            b->pool->bytes -= cost;
        } else {
            b->table = p;
            b->mapping = map;
            b->table_charge = cost;
        }
    }
    if (fd >= 0 && close(fd) < 0 && !r)
        r = -errno;
    if (r) {
        forget_table(b);
        return fail(b, r, 0);
    }
    b->rows = (uint32_t)(map / 16);
    b->have_table = true;
    return b->error.code;
}
bool gb_gpu_offer_main_device(const struct gb_gpu_offer *o, dev_t *device)
{
    if (!o || !o->has_main)
        return false;
    if (device)
        *device = o->main;
    return true;
}
int gb_gpu_feedback_main_device(struct gb_gpu_feedback *b, const void *data, size_t bytes)
{
    int r = start(b);
    if (r)
        return r;
    if (!data || bytes != sizeof(dev_t) || b->next->has_main || b->fields || b->next->count)
        return fail(b, -EPROTO, 0);
    memcpy(&b->next->main, data, bytes);
    b->next->has_main = true;
    return 0;
}
int gb_gpu_feedback_device(struct gb_gpu_feedback *b, const void *data, size_t bytes)
{
    int r = start(b);
    if (r)
        return r;
    if (!data || bytes != sizeof(dev_t) || (b->fields & DEVICE))
        return fail(b, -EPROTO, 0);
    memcpy(&b->device, data, sizeof(b->device));
    b->fields |= DEVICE;
    return 0;
}
int gb_gpu_feedback_flags(struct gb_gpu_feedback *b, uint32_t flags)
{
    int r = start(b);
    if (r)
        return r;
    if ((!flags && !b->next->has_main) || (b->fields & FLAGS))
        return fail(b, -EPROTO, 0);
    b->flags = flags;
    b->fields |= FLAGS;
    return 0;
}
static size_t first_pair(const struct gb_gpu_offer *o, size_t tranche)
{
    return tranche ? o->tranches[tranche - 1].end : 0;
}
int gb_gpu_feedback_indices(struct gb_gpu_feedback *b, const void *data, size_t bytes)
{
    int r = start(b);
    if (r)
        return r;
    struct gb_gpu_offer *o = b->next;
    size_t first = first_pair(o, o->count), required;
    if ((bytes && !data) || bytes % 2 || !b->have_table)
        return fail(b, -EPROTO, o->pairs - first);
    if (ckd_add(&required, o->pairs, bytes / 2))
        return fail(b, -EOVERFLOW, o->pairs - first);
    void *m;
    r = grow(b->pool, o->formats, o->pairs, &o->pair_capacity, required, sizeof(*o->formats), &m);
    if (r)
        return fail(b, r, o->pairs - first);
    o->formats = m;
    const uint8_t *p = data;
    for (size_t at = 0; at < bytes; at += 2) {
        uint16_t row;
        memcpy(&row, p + at, 2);
        if (row >= b->rows)
            return fail(b, -EPROTO, o->pairs - first);
        const uint8_t *entry = b->table + (size_t)row * 16;
        uint32_t format;
        uint64_t modifier;
        memcpy(&format, entry, 4);
        memcpy(&modifier, entry + 8, 8);
        o->formats[o->pairs++] =
            (struct gb_gpu_pair){format, (uint32_t)(modifier >> 32), (uint32_t)modifier};
    }
    b->fields |= INDICES;
    return 0;
}
static int compare(const void *lhs, const void *rhs)
{
    const struct gb_gpu_pair *a = lhs, *b = rhs;
    if (a->format != b->format)
        return a->format < b->format ? -1 : 1;
    if (a->hi != b->hi)
        return a->hi < b->hi ? -1 : 1;
    return (a->lo > b->lo) - (a->lo < b->lo);
}
/* Bounded in-place repair for unordered keys. Ordered input uses neither
 * sorting scratch nor the heap. A supported table may have 65,536 rows. */
static void pair_down(struct gb_gpu_pair *p, size_t index, size_t n, struct gb_gpu_pair key)
{
    while (index < n / 2) {
        size_t child = 2 * index + 1;
        if (child + 1 < n && compare(p + child, p + child + 1) < 0)
            ++child;
        if (compare(&key, p + child) >= 0)
            break;
        p[index] = p[child];
        index = child;
    }
    p[index] = key;
}
static void sort_pairs(struct gb_gpu_pair *p, size_t n)
{
    for (size_t i = n / 2; i--;)
        pair_down(p, i, n, p[i]);
    while (n > 1) {
        struct gb_gpu_pair last = p[--n];
        p[n] = p[0];
        pair_down(p, 0, n, last);
    }
}
int gb_gpu_feedback_tranche(struct gb_gpu_feedback *b)
{
    int r = start(b);
    if (r)
        return r;
    if (b->fields != (DEVICE | FLAGS | INDICES))
        return fail(b, -EPROTO, 0);
    struct gb_gpu_offer *o = b->next;
    size_t first = first_pair(o, o->count), n = o->pairs - first;
    if (n > 1) {
        struct gb_gpu_pair *pairs = o->formats + first;
        for (size_t i = 1; i < n; ++i)
            if (compare(pairs + i - 1, pairs + i) > 0) {
                sort_pairs(pairs, n);
                break;
            }
        for (size_t i = 1; i < n; ++i)
            if (!compare(pairs + i - 1, pairs + i))
                return fail(b, -EPROTO, i);
    }
    size_t required;
    if (ckd_add(&required, o->count, 1))
        return fail(b, -EOVERFLOW, 0);
    void *m;
    r = grow(b->pool, o->tranches, o->count, &o->capacity, required, sizeof(*o->tranches), &m);
    if (r)
        return fail(b, r, 0);
    o->tranches = m;
    o->tranches[o->count++] = (struct gb_gpu_tranche){b->device, o->pairs, b->flags};
    b->sampling |= (b->flags & GB_GPU_SAMPLING) != 0;
    b->fields = 0;
    return 0;
}
/* Check duplicate keys across equal device/flag groups without flattening or
 * changing preference order. The root advances only to the next competing
 * head in its own group; unrelated tranches retire in one step. */
struct cursor {
    dev_t device;
    uint32_t flags;
    size_t tranche, at, end;
};
static int cursor_order(const struct gb_gpu_offer *o, const struct cursor *a,
                        const struct cursor *b)
{
    if (a->device != b->device)
        return a->device < b->device ? -1 : 1;
    if (a->flags != b->flags)
        return a->flags < b->flags ? -1 : 1;
    return compare(o->formats + a->at, o->formats + b->at);
}
static void cursor_down(const struct gb_gpu_offer *o, struct cursor *heap, size_t i, size_t n,
                        struct cursor v)
{
    while (i < n / 2) {
        size_t k = 2 * i + 1;
        if (k + 1 < n && cursor_order(o, heap + k + 1, heap + k) < 0)
            ++k;
        if (cursor_order(o, &v, heap + k) <= 0)
            break;
        heap[i] = heap[k];
        i = k;
    }
    heap[i] = v;
}
int gb_gpu_offer_validate_devices(const struct gb_gpu_offer *o, gb_gpu_device_identity canonical,
                                  void *context, struct gb_gpu_batch_error *diag)
{
    if (!o)
        return -EINVAL;
    if (o->count < 2 && !(o->has_main && canonical))
        return 0;
    struct cursor local[12], *heap = local, *heap_alloc = nullptr;
    size_t bytes = 0;
    if (o->count > sizeof(local) / sizeof(*local)) {
        if (ckd_mul(&bytes, o->count, sizeof(*heap)))
            return -EOVERFLOW;
        void *allocated = nullptr;
        int r = allocate(o->pool, bytes, &allocated);
        if (r)
            return r;
        heap = heap_alloc = allocated;
    }
    size_t n = 0, at = 0;
    bool require_main = o->has_main && canonical, have_main = false;
    dev_t main = require_main ? canonical(context, o->main) : 0;
    for (size_t t = 0; t < o->count; ++t) {
        struct gb_gpu_tranche tr = o->tranches[t];
        dev_t device = canonical ? canonical(context, tr.target) : tr.target;
        have_main |= device == main;
        if (tr.end > at)
            heap[n++] = (struct cursor){device, tr.flags, t, at, tr.end};
        at = tr.end;
    }
    for (size_t k = n / 2; k--;)
        cursor_down(o, heap, k, n, heap[k]);
    int r = 0;
    while (n > 1) {
        struct cursor a = heap[0],
                      b = heap[n > 2 && cursor_order(o, heap + 2, heap + 1) < 0 ? 2 : 1];
        if (a.device == b.device && a.flags == b.flags &&
            compare(o->formats + a.end - 1, o->formats + b.at) >= 0) {
            size_t lo = a.at, hi = a.end;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (compare(o->formats + mid, o->formats + b.at) < 0)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            a.at = lo;
            if (!compare(o->formats + a.at, o->formats + b.at)) {
                struct cursor later = a.tranche > b.tranche ? a : b;
                if (diag)
                    *diag = (struct gb_gpu_batch_error){-EPROTO, later.tranche,
                                                        later.at - first_pair(o, later.tranche)};
                r = -EPROTO;
                break;
            }
        } else
            a.at = a.end;
        if (a.at == a.end)
            a = heap[--n];
        cursor_down(o, heap, 0, n, a);
    }
    if (!r && require_main && !have_main) {
        r = -EPROTO;
        if (diag)
            *diag = (struct gb_gpu_batch_error){r, o->count, 0};
    }
    if (heap_alloc) {
        free(heap_alloc);
        o->pool->bytes -= bytes;
    }
    return r;
}
static bool equivalent(const struct gb_gpu_offer *a, const struct gb_gpu_offer *b)
{
    if (!a || a->count != b->count || a->pairs != b->pairs || a->has_main != b->has_main ||
        a->main != b->main)
        return false;
    for (size_t i = 0; i < a->count; ++i) {
        const struct gb_gpu_tranche *x = a->tranches + i, *y = b->tranches + i;
        if (x->end != y->end || x->flags != y->flags || x->target != y->target)
            return false;
    }
    return !a->pairs || !memcmp(a->formats, b->formats, a->pairs * sizeof(*a->formats));
}
int gb_gpu_feedback_complete(struct gb_gpu_feedback *b, uint32_t version,
                             gb_gpu_device_identity canonical, void *context,
                             struct gb_gpu_batch_error *error)
{
    if (!b)
        return -EINVAL;
    if (!b->error.code && (version < 4 || !b->next || !b->next->count || b->fields ||
                           b->next->has_main != (version < 6) || (version >= 6 && !b->sampling)))
        fail(b, -EPROTO, 0);
    if (!b->error.code) {
        int r = gb_gpu_offer_validate_devices(b->next, canonical, context, &b->error);
        if (r && !b->error.code)
            fail(b, r, 0);
    }
    if (!b->error.code && !equivalent(b->current, b->next)) {
        uint64_t revision = b->current ? b->current->revision : 0;
        if (revision == UINT64_MAX)
            fail(b, -EOVERFLOW, 0);
        else {
            b->next->revision = revision + 1;
            gb_gpu_offer_release(b->current);
            b->current = b->next;
            b->next = nullptr;
        }
    }
    if (error)
        *error = b->error;
    int r = b->error.code;
    gb_gpu_offer_release(b->next);
    b->next = nullptr;
    b->error = (struct gb_gpu_batch_error){};
    b->fields = 0;
    b->sampling = false;
    return r;
}
void gb_gpu_offer_acquire(struct gb_gpu_offer *o)
{
    if (!o || o->refs == SIZE_MAX)
        abort();
    ++o->refs;
}
int gb_gpu_feedback_done(struct gb_gpu_feedback *b, struct gb_gpu_batch_error *error)
{
    return gb_gpu_feedback_complete(b, 6, nullptr, nullptr, error);
}
struct gb_gpu_offer *gb_gpu_feedback_capture(const struct gb_gpu_feedback *b)
{
    if (!b || !b->current)
        return nullptr;
    gb_gpu_offer_acquire(b->current);
    return b->current;
}
void gb_gpu_offer_release(struct gb_gpu_offer *o)
{
    if (!o || --o->refs)
        return;
    struct pool *p = o->pool;
    p->bytes -=
        sizeof(*o) + o->capacity * sizeof(*o->tranches) + o->pair_capacity * sizeof(*o->formats);
    free(o->tranches);
    free(o->formats);
    free(o);
    unref(p);
}
size_t gb_gpu_offer_tranches(const struct gb_gpu_offer *o)
{
    return o ? o->count : 0;
}
const struct gb_gpu_tranche *gb_gpu_offer_tranche(const struct gb_gpu_offer *o, size_t i)
{
    return o && i < o->count ? o->tranches + i : nullptr;
}
const struct gb_gpu_pair *gb_gpu_offer_pairs(const struct gb_gpu_offer *o, size_t i, size_t *count)
{
    if (!o || !count || i >= o->count)
        return nullptr;
    size_t first = first_pair(o, i);
    *count = o->tranches[i].end - first;
    return *count ? o->formats + first : nullptr;
}
int gb_gpu_offer_allocate(const struct gb_gpu_offer *o, size_t n, void **out)
{
    return o && out && n ? allocate(o->pool, n, out) : -EINVAL;
}
void gb_gpu_offer_deallocate(const struct gb_gpu_offer *o, void *p, size_t n)
{
    if (p) {
        free(p);
        o->pool->bytes -= n;
    }
}
bool gb_gpu_offer_contains(const struct gb_gpu_offer *o, size_t i, uint32_t format,
                           uint64_t modifier)
{
    size_t n = 0;
    const struct gb_gpu_pair *pairs = gb_gpu_offer_pairs(o, i, &n);
    struct gb_gpu_pair key = {format, (uint32_t)(modifier >> 32), (uint32_t)modifier};
    return n && bsearch(&key, pairs, n, sizeof(key), compare);
}
uint64_t gb_gpu_offer_revision(const struct gb_gpu_offer *o)
{
    return o ? o->revision : 0;
}
size_t gb_gpu_feedback_bytes(const struct gb_gpu_feedback *b)
{
    return b ? b->pool->bytes : 0;
}
size_t gb_gpu_feedback_peak(const struct gb_gpu_feedback *b)
{
    return b ? b->pool->peak : 0;
}
