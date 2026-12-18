#include "composition.h"
#include "protocol/utf8.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct gb_composition_pool {
    size_t used, limit, refs, peak;
    uint64_t revision;
    struct gb_composition *head;
};
struct string {
    uint8_t *data;
    uint32_t len, cap;
};
/* Before reduction, +/- (bit ordinal + 1) at a byte boundary. Privately
 * reused for (exclusive end, mask) after all events at that boundary retire. */
struct boundary {
    uint32_t at;
    int32_t tag;
};
struct gb_composition {
    struct gb_composition_pool *pool;
    struct gb_composition *next, **link;
    struct string preedit, commit;
    struct boundary *edges, local[4];
    size_t count, capacity;
    uint8_t *dense;
    size_t dense_bytes, promote_at;
    unsigned width;
    int32_t begin, end;
    int preedit_error, hint_error, commit_error;
    bool has_preedit, delete, indexed, lent;
    size_t extra;
    alignas(max_align_t) unsigned char storage[];
};
struct gb_preedit {
    struct gb_composition_pool *pool;
    size_t refs;
    uint32_t length;
    uint8_t data[];
};
static void charge(struct gb_composition_pool *p, size_t bytes)
{
    p->used += bytes;
    if (p->used > p->peak)
        p->peak = p->used;
}
static void reclaim_string(struct gb_composition_pool *p, struct string *s, const void *keep)
{
    if (!s->len && s->data && s->data != keep) {
        free(s->data);
        p->used -= s->cap;
        *s = (struct string){};
    }
}
/* Reclaim idle scratch only on admission pressure. Pending text, an outstanding
 * commit loan and externally retained preedit images keep their exact lifetime. */
static bool space(struct gb_composition_pool *p, size_t bytes, const void *keep)
{
    size_t before = p->used;
    for (struct gb_composition *c = p->head; c && bytes > p->limit - p->used; c = c->next) {
        reclaim_string(p, &c->preedit, keep);
        if (!c->lent)
            reclaim_string(p, &c->commit, keep);
        if (!c->count && c->edges != c->local && c->edges != keep) {
            p->used -= c->capacity * sizeof(*c->edges);
            free(c->edges);
            c->edges = c->local;
            c->capacity = 4;
        }
        if (!c->indexed && c->dense && c->dense != keep) {
            p->used -= c->dense_bytes;
            free(c->dense);
            c->dense = nullptr;
            c->dense_bytes = 0;
        }
    }
    if (p->used < before && p->revision < UINT64_MAX)
        ++p->revision;
    return bytes <= p->limit - p->used;
}
static void acquire_pool(struct gb_composition_pool *p)
{
    if (p->refs++ == SIZE_MAX)
        abort();
}
int gb_composition_pool_create(struct gb_composition_pool **out, size_t limit)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (limit < sizeof(struct gb_composition_pool))
        return -ENOSPC;
    struct gb_composition_pool *p = malloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    *p = (struct gb_composition_pool){
        .used = sizeof(*p), .limit = limit, .refs = 1, .peak = sizeof(*p), .revision = 1};
    *out = p;
    return 0;
}
void gb_composition_pool_release(struct gb_composition_pool *p)
{
    if (!p || --p->refs)
        return;
    if (p->used != sizeof(*p))
        abort();
    free(p);
}
size_t gb_composition_used(const struct gb_composition_pool *p)
{
    return p ? p->used : 0;
}
size_t gb_composition_peak(const struct gb_composition_pool *p)
{
    return p ? p->peak : 0;
}
void gb_composition_set_limit(struct gb_composition_pool *p, size_t limit)
{
    if (limit < p->used)
        abort();
    p->limit = limit;
    if (p->revision < UINT64_MAX)
        ++p->revision;
}
bool gb_composition_in_pool(const struct gb_composition *c, const struct gb_composition_pool *p)
{
    return c && c->pool == p;
}
uint64_t gb_composition_space_revision(const struct gb_composition_pool *p)
{
    return p ? p->revision : 0;
}
int gb_composition_create_extra(struct gb_composition **out, struct gb_composition_pool *p,
                                size_t extra, void **tail)
{
    if (!out || !p)
        return -EINVAL;
    *out = nullptr;
    size_t size;
    if ((extra && !tail) || ckd_add(&size, sizeof(struct gb_composition), extra))
        return -EINVAL;
    if (!space(p, size, nullptr))
        return -ENOSPC;
    struct gb_composition *c = calloc(1, size);
    if (!c)
        return -ENOMEM;
    c->pool = p;
    c->edges = c->local;
    c->capacity = 4;
    c->extra = extra;
    if (tail)
        *tail = c->storage;
    c->next = p->head;
    c->link = &p->head;
    if (c->next)
        c->next->link = &c->next;
    p->head = c;
    charge(p, size);
    acquire_pool(p);
    *out = c;
    return 0;
}
int gb_composition_create(struct gb_composition **out, struct gb_composition_pool *p)
{
    return gb_composition_create_extra(out, p, 0, nullptr);
}
void gb_composition_reset(struct gb_composition *c)
{
    if (!c)
        return;
    if ((c->lent || c->commit.len || c->preedit.len || c->count || c->indexed) &&
        c->pool->revision < UINT64_MAX)
        ++c->pool->revision;
    c->count = 0;
    c->preedit.len = c->commit.len = 0;
    c->begin = c->end = 0;
    c->preedit_error = c->hint_error = c->commit_error = 0;
    c->has_preedit = c->delete = c->indexed = c->lent = false;
}
void gb_composition_destroy(struct gb_composition **out)
{
    if (!out || !*out)
        return;
    struct gb_composition *c = *out;
    struct gb_composition_pool *p = c->pool;
    *c->link = c->next;
    if (c->next)
        c->next->link = c->link;
    p->used -= sizeof(*c) + c->extra + (size_t)c->preedit.cap + c->commit.cap + c->dense_bytes;
    if (p->revision < UINT64_MAX)
        ++p->revision;
    if (c->edges != c->local) {
        p->used -= c->capacity * sizeof(*c->edges);
        free(c->edges);
    }
    free(c->dense);
    free(c->preedit.data);
    free(c->commit.data);
    free(c);
    *out = nullptr;
    gb_composition_pool_release(p);
}
static int copy_string(struct gb_composition_pool *p, struct string *s, struct gb_bytes text)
{
    s->len = 0;
    if (text.length && !text.data)
        return -EINVAL;
    if (text.length > INT32_MAX)
        return -EOVERFLOW;
    if (text.length > s->cap) {
        if (!space(p, text.length - s->cap, s->data))
            return -ENOSPC;
        size_t room = p->limit - p->used;
        uint32_t cap = s->cap > UINT32_MAX / 2 ? UINT32_MAX : s->cap * 2;
        if (cap < text.length || cap - s->cap > room)
            cap = text.length;
        void *data = realloc(s->data, cap);
        if (!data)
            return -ENOMEM;
        s->data = data;
        charge(p, cap - s->cap);
        s->cap = cap;
    }
    if (text.length)
        memmove(s->data, text.data, text.length);
    s->len = text.length;
    return 0;
}
void gb_composition_commit(struct gb_composition *c, struct gb_bytes text)
{
    if (!c)
        return;
    c->commit_error = copy_string(c->pool, &c->commit, text);
}
void gb_composition_preedit(struct gb_composition *c, struct gb_bytes text, int32_t begin,
                            int32_t end)
{
    if (!c)
        return;
    if (c->has_preedit) {
        c->count = 0;
        c->hint_error = 0;
        c->indexed = false;
    }
    c->has_preedit = true;
    c->begin = begin;
    c->end = end;
    c->preedit_error = copy_string(c->pool, &c->preedit, text);
    /* The representation crossover depends on the string extent. Establish
     * it once; ordinary hint receipt only compares the retained endpoint count. */
    c->width = text.length <= UINT8_MAX ? 1 : text.length <= UINT16_MAX ? 2 : 4;
    c->promote_at = SIZE_MAX;
    size_t bytes;
    if (c->preedit.len && !ckd_mul(&bytes, (size_t)c->preedit.len, 7u * c->width)) {
        size_t edges = (bytes + sizeof(*c->edges) - 1) / sizeof(*c->edges);
        c->promote_at = edges > 10 ? edges - 2 : 8;
    }
}
static int grow_edges(struct gb_composition *c)
{
    if (c->capacity - c->count >= 2)
        return 0;
    size_t old = c->edges == c->local ? 0 : c->capacity;
    if (!space(c->pool, (c->count + 2 - old) * sizeof(*c->edges), c->edges))
        return -ENOSPC;
    size_t room = (c->pool->limit - c->pool->used) / sizeof(*c->edges);
    size_t maximum = old + room, needed;
    if (ckd_add(&needed, c->count, (size_t)2) || needed > maximum)
        return -ENOSPC;
    size_t next = c->capacity > maximum / 2 ? maximum : 2 * c->capacity;
    struct boundary *data = c->edges == c->local ? malloc(next * sizeof(*data))
                                                 : realloc(c->edges, next * sizeof(*data));
    if (!data)
        return -ENOMEM;
    if (c->edges == c->local)
        memcpy(data, c->local, c->count * sizeof(*data));
    charge(c->pool, (next - old) * sizeof(*data));
    c->edges = data;
    c->capacity = next;
    return 0;
}
static bool valid_index(const struct string *s, uint32_t pos)
{
    return pos == s->len || (pos < s->len && (s->data[pos] & 0xc0) != 0x80);
}
static uint32_t maximum_end(const struct gb_composition *c, size_t at)
{
    if (c->width == 1)
        return c->dense[at];
    if (c->width == 2)
        return ((const uint16_t *)c->dense)[at];
    return ((const uint32_t *)c->dense)[at];
}
static void index_interval(struct gb_composition *c, uint32_t a, uint32_t b, unsigned bit)
{
    if (a == b)
        return;
    size_t at = (size_t)a * 7 + bit;
    if (b <= maximum_end(c, at))
        return;
    if (c->width == 1)
        c->dense[at] = (uint8_t)b;
    else if (c->width == 2)
        ((uint16_t *)c->dense)[at] = (uint16_t)b;
    else
        ((uint32_t *)c->dense)[at] = b;
}
static int promote(struct gb_composition *c)
{
    uint32_t len = c->preedit.len;
    unsigned width = c->width;
    size_t size;
    if (ckd_mul(&size, (size_t)len, 7 * width))
        return 0;
    if (ckd_add(&size, size, sizeof(*c->edges) - 1))
        return 0;
    size &= ~(sizeof(*c->edges) - 1);
    if (size > c->dense_bytes) {
        if (size - c->dense_bytes > c->pool->limit - c->pool->used) {
            c->promote_at = c->count < 4 ? 8 : 2 * c->count;
            return 0;
        }
        void *grown = realloc(c->dense, size);
        if (!grown)
            return 0; /* The sparse representation still owns every interval. */
        charge(c->pool, size - c->dense_bytes);
        c->dense_bytes = size;
        c->dense = grown;
    }
    memset(c->dense, 0, size);
    c->width = width;
    for (size_t i = 0; i < c->count; i += 2) {
        uint32_t a = c->edges[i].at, b = c->edges[i + 1].at;
        if (!valid_index(&c->preedit, a) || !valid_index(&c->preedit, b))
            return -EINVAL;
        index_interval(c, a, b, (unsigned)c->edges[i].tag - 1);
    }
    if (c->edges != c->local) {
        c->pool->used -= c->capacity * sizeof(*c->edges);
        free(c->edges);
        c->edges = c->local;
        c->capacity = 4;
    }
    c->indexed = true;
    c->count = 0;
    return 0;
}
static int interval(struct gb_composition *c, uint32_t a, uint32_t b, int32_t bit)
{
    if (b < a)
        return -EINVAL;
    if (c->has_preedit) {
        if (!valid_index(&c->preedit, a) || !valid_index(&c->preedit, b))
            return -EINVAL;
        if (a == b)
            return 0;
    }
    if (!c->indexed && c->count >= 2 && c->edges[c->count - 2].tag == bit + 1 &&
        c->edges[c->count - 2].at == a && c->edges[c->count - 1].at == b)
        return 0;
    if (!c->indexed && c->has_preedit && c->count >= c->promote_at) {
        int r = promote(c);
        if (r)
            return r;
    }
    if (c->indexed) {
        index_interval(c, a, b, (unsigned)bit);
        return 0;
    }
    int r = grow_edges(c);
    if (r)
        return r;
    c->edges[c->count++] = (struct boundary){a, bit + 1};
    c->edges[c->count++] = (struct boundary){b, -(bit + 1)};
    return 0;
}
void gb_composition_hint(struct gb_composition *c, uint32_t a, uint32_t b, uint32_t hint)
{
    if (!c || c->hint_error)
        return;
    c->hint_error = hint >= 1 && hint <= 7 ? interval(c, a, b, (int32_t)hint - 1) : -EINVAL;
}
void gb_composition_delete(struct gb_composition *c, uint32_t before, uint32_t after)
{
    if (c)
        c->delete = before || after;
}
static int edge_order(const void *left, const void *right)
{
    const struct boundary *a = left, *b = right;
    if (a->at != b->at)
        return (a->at > b->at) - (a->at < b->at);
    /* Starts precede ends, including an empty input range. */
    return (b->tag > a->tag) - (b->tag < a->tag);
}
static void sift(struct boundary *v, size_t n, size_t root)
{
    while (root < n / 2) {
        size_t child = 2 * root + 1;
        if (child + 1 < n && edge_order(v + child, v + child + 1) < 0)
            ++child;
        if (edge_order(v + root, v + child) >= 0)
            break;
        struct boundary tmp = v[root];
        v[root] = v[child];
        v[child] = tmp;
        root = child;
    }
}
static int sort_edges(struct gb_composition *c)
{
    size_t n = c->count;
    bool sorted = true;
    uint32_t largest = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t pos = c->edges[i].at;
        if (!valid_index(&c->preedit, pos))
            return -EINVAL;
        if (i && c->edges[i - 1].at > pos)
            sorted = false;
        if (pos > largest)
            largest = pos;
    }
    if (sorted)
        return 0;
    if (n <= 24) {
        for (size_t i = 1; i < n; ++i) {
            struct boundary x = c->edges[i];
            size_t j = i;
            while (j && c->edges[j - 1].at > x.at) {
                c->edges[j] = c->edges[j - 1];
                --j;
            }
            c->edges[j] = x;
        }
        return 0;
    }
    /* A byte-index radix needs only the significant digits of this string.
     * Reuse the dense contender's scratch. If growth cannot be admitted the
     * input is still complete and can be sorted in place. */
    size_t bytes = n * sizeof(*c->edges);
    if (bytes > c->dense_bytes && bytes - c->dense_bytes <= c->pool->limit - c->pool->used) {
        void *grown = realloc(c->dense, bytes);
        if (grown) {
            charge(c->pool, bytes - c->dense_bytes);
            c->dense = grown;
            c->dense_bytes = bytes;
        }
    }
    if (bytes > c->dense_bytes) {
        for (size_t i = n / 2; i; --i)
            sift(c->edges, n, i - 1);
        for (size_t i = n - 1; i; --i) {
            struct boundary tmp = c->edges[0];
            c->edges[0] = c->edges[i];
            c->edges[i] = tmp;
            sift(c->edges, i, 0);
        }
        return 0;
    }
    struct boundary *from = c->edges, *to = (void *)c->dense;
    for (unsigned shift = 0; largest; shift += 8, largest >>= 8) {
        size_t digit[256] = {};
        for (size_t i = 0; i < n; ++i)
            ++digit[(from[i].at >> shift) & 255u];
        size_t start = 0;
        for (unsigned i = 0; i < 256; ++i) {
            size_t count = digit[i];
            digit[i] = start;
            start += count;
        }
        for (size_t i = 0; i < n; ++i)
            to[digit[(from[i].at >> shift) & 255u]++] = from[i];
        struct boundary *tmp = from;
        from = to;
        to = tmp;
    }
    if (from != c->edges) {
        size_t cap = c->capacity;
        c->edges = from;
        c->capacity = c->dense_bytes / sizeof(*from);
        c->dense = (uint8_t *)to;
        c->dense_bytes = cap * sizeof(*to);
    }
    return 0;
}
static uint32_t dense_masks(struct gb_composition *c)
{
    uint32_t far[7] = {}, count = 0, previous = UINT32_MAX;
    int32_t low = c->begin < c->end ? c->begin : c->end,
            high = c->begin > c->end ? c->begin : c->end;
    for (uint32_t p = 0; p < c->preedit.len; ++p) {
        uint32_t mask = 0;
        for (unsigned bit = 0; bit < 7; ++bit) {
            uint32_t end = maximum_end(c, (size_t)p * 7 + bit);
            if (end > far[bit])
                far[bit] = end;
            if (p < far[bit])
                mask |= 1u << bit;
        }
        if ((int32_t)p >= low && (int32_t)p < high)
            mask |= GB_PREEDIT_CURSOR_RANGE;
        /* Every value in source row p has been consumed. Pack one byte in
         * front of the next unread row and retain its complete interpretation. */
        c->dense[p] = (uint8_t)mask;
        count += mask != previous;
        previous = mask;
    }
    return count;
}
static int prepare(struct gb_composition *c, struct gb_preedit **out)
{
    if (c->preedit_error || c->hint_error)
        return c->preedit_error ? c->preedit_error : c->hint_error;
    struct string *s = &c->preedit;
    if (c->begin < 0 || c->end < 0) {
        if (c->begin != -1 || c->end != -1)
            return -EINVAL;
    } else if (!valid_index(s, (uint32_t)c->begin) || !valid_index(s, (uint32_t)c->end))
        return -EINVAL;
    if (c->count && c->has_preedit && !c->indexed && c->count >= c->promote_at) {
        int r = promote(c);
        if (r)
            return r;
    }
    uint32_t low = (uint32_t)(c->begin < c->end ? c->begin : c->end);
    uint32_t high = (uint32_t)(c->begin > c->end ? c->begin : c->end);
    if (!s->len) {
        for (size_t i = 0; i < c->count; ++i)
            if (c->edges[i].at)
                return -EINVAL;
        return 0;
    }
    if (c->count) {
        int r = sort_edges(c);
        if (r)
            return r;
    }
    size_t active[7] = {}, runs = 0;
    uint32_t splits = 0;
    uint32_t last = 0, mask = 0;
    for (size_t i = 0; i < c->count;) {
        uint32_t pos = c->edges[i].at, prior = mask;
        do {
            int32_t tag = c->edges[i++].tag;
            unsigned bit = (unsigned)abs(tag) - 1;
            if (tag > 0) {
                ++active[bit];
                mask |= 1u << bit;
            } else if (!--active[bit])
                mask &= ~(1u << bit);
        } while (i < c->count && c->edges[i].at == pos);
        if (mask != prior) {
            if (pos > last) {
                c->edges[runs++] = (struct boundary){pos, (int32_t)prior};
                if (low != high)
                    splits +=
                        (uint32_t)(last < low && low < pos) + (uint32_t)(last < high && high < pos);
            }
            last = pos;
        }
    }
    if (mask)
        abort();
    /* A trailing unhinted run needs no extra scratch entry. */
    if (low != high)
        splits += (uint32_t)(last < low && low < s->len) + (uint32_t)(last < high && high < s->len);
    uint64_t n = c->indexed ? dense_masks(c) : runs + (last < s->len) + splits;
    uint64_t length = GB_PREEDIT_HEADER + n * GB_PREEDIT_RUN + s->len;
    if (length > UINT32_MAX)
        return -EOVERFLOW;
    size_t allocation = sizeof(struct gb_preedit) + (size_t)length;
    if (!space(c->pool, allocation, nullptr))
        return -ENOSPC;
    struct gb_preedit *im = malloc(allocation);
    if (!im)
        return -ENOMEM;
    *im = (struct gb_preedit){c->pool, 1, (uint32_t)length};
    uint8_t *p = im->data;
    gb_put_u32(p, GB_PREEDIT_MAGIC);
    gb_put_u32(p + 4, im->length);
    gb_put_u32(p + 8, s->len);
    gb_put_u32(p + 12, (uint32_t)n);
    gb_put_u32(p + 16, (uint32_t)c->begin);
    gb_put_u32(p + 20, (uint32_t)c->end);
    uint32_t pos = 0, units = 0, a = UINT32_MAX, b = UINT32_MAX;
    uint8_t *run = p + GB_PREEDIT_HEADER;
    size_t base = 0;
    for (size_t i = 0; i < n; ++i, run += GB_PREEDIT_RUN) {
        uint32_t run_mask = base < runs ? (uint32_t)c->edges[base].tag : 0;
        uint32_t end = base < runs ? c->edges[base].at : s->len;
        if (c->indexed) {
            run_mask = c->dense[pos];
            end = pos + 1;
            while (end < s->len && c->dense[end] == run_mask)
                ++end;
        } else {
            uint32_t stop = end;
            if (low != high) {
                if (pos >= low && pos < high)
                    run_mask |= GB_PREEDIT_CURSOR_RANGE;
                if (pos < low && low < end)
                    end = low;
                if (pos < high && high < end)
                    end = high;
            }
            if (end == stop)
                ++base;
        }
        while (pos < end) {
            if (pos == (uint32_t)c->begin)
                a = units;
            if (pos == (uint32_t)c->end)
                b = units;
            uint32_t width = gb_utf8_scalar(s->data + pos, end - pos);
            if (!width || !s->data[pos]) {
                free(im);
                return -EILSEQ;
            }
            pos += width;
            units += 1u + (width == 4);
        }
        gb_put_u32(run, end);
        gb_put_u32(run + 4, units);
        gb_put_u32(run + 8, run_mask);
    }
    if (pos == (uint32_t)c->begin)
        a = units;
    if (pos == (uint32_t)c->end)
        b = units;
    gb_put_u32(p + 24, a);
    gb_put_u32(p + 28, b);
    memcpy(run, s->data, s->len);
    acquire_pool(c->pool);
    charge(c->pool, allocation);
    *out = im;
    return 0;
}
struct gb_composition_edit gb_composition_done(struct gb_composition *c)
{
    struct gb_composition_edit edit = {};
    if (!c) {
        edit.commit_error = edit.preedit_error = -EINVAL;
        return edit;
    }
    edit.commit_error = c->delete ? -ENOTSUP : c->commit_error;
    if (!edit.commit_error && c->commit.len) {
        if (memchr(c->commit.data, 0, c->commit.len) ||
            gb_utf8_portable_prefix(c->commit.data, c->commit.len) != c->commit.len)
            edit.commit_error = -EILSEQ;
        else
            edit.commit = (struct gb_bytes){c->commit.data, c->commit.len};
    }
    edit.preedit_error = prepare(c, &edit.preedit);
    gb_composition_reset(c);
    c->lent = edit.commit.length != 0;
    return edit;
}
void gb_preedit_acquire(struct gb_preedit *im)
{
    if (im && im->refs++ == SIZE_MAX)
        abort();
}
void gb_preedit_release(struct gb_preedit *im)
{
    if (!im || --im->refs)
        return;
    struct gb_composition_pool *p = im->pool;
    p->used -= sizeof(*im) + im->length;
    if (p->revision < UINT64_MAX)
        ++p->revision;
    free(im);
    gb_composition_pool_release(p);
}
struct gb_bytes gb_preedit_bytes(const struct gb_preedit *im)
{
    return im ? (struct gb_bytes){im->data, im->length} : (struct gb_bytes){};
}
int gb_ime_sent(struct gb_ime_serial *s, enum gb_ime_request request)
{
    if (!s || request > GB_IME_DISABLE ||
        (request == GB_IME_UPDATE && (!s->activation || !s->feedback)))
        return -EINVAL;
    if (s->commits == UINT32_MAX)
        return -EOVERFLOW;
    ++s->commits;
    if (request == GB_IME_ENABLE) {
        s->activation = s->commits;
        s->feedback = true;
    } else if (request == GB_IME_DISABLE)
        gb_ime_left(s);
    return 0;
}
bool gb_ime_done(struct gb_ime_serial *s, uint32_t serial)
{
    if (!s || !s->activation || serial < s->activation || serial > s->commits)
        return false;
    s->feedback = serial == s->commits;
    return true;
}
void gb_ime_left(struct gb_ime_serial *s)
{
    if (s) {
        s->activation = 0;
        s->feedback = false;
    }
}
