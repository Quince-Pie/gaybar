/* Immutable sparse chunk directory. One path is used for arbitrarily wide keys.
 * LEAF_SHIFT=63 produces the flat sorted-merge control with the same payload representation. */
#ifndef LEAF_SHIFT
#define LEAF_SHIFT 6
#endif
enum domain { TEXT_ROWS, VISUAL_ROWS, SCROLL_ROWS, DOMAIN_COUNT };
struct incoming {
    uint64_t key;
    uint32_t op;
};
static size_t row_bytes(unsigned d)
{
    return d == TEXT_ROWS     ? sizeof(struct patch_text_entry)
           : d == VISUAL_ROWS ? sizeof(struct patch_visual_entry)
                              : sizeof(struct patch_scroll_entry);
}
static uint64_t row_key(const void *r)
{
    uint64_t k;
    memcpy(&k, r, sizeof k);
    return k;
}
static const void *row_at(const struct overlay_leaf *l, unsigned d, uint32_t i)
{
    return l->rows + (size_t)i * row_bytes(d);
}
static size_t leaf_drop(struct overlay_leaf *l)
{
    if (!l || --l->refs)
        return 0;
    size_t b = l->bytes;
    free(l);
    return b;
}
static size_t head_drop(struct overlay_head *h)
{
    if (!h || --h->refs)
        return 0;
    size_t bytes = h->bytes;
    for (uint32_t i = 0; i < h->count; i++)
        bytes += leaf_drop(h->slots[i].leaf);
    free(h);
    return bytes;
}
static size_t dispose_patch(struct patch_state *p)
{
    if (!p)
        return 0;
    size_t b = sizeof(*p);
    for (unsigned d = 0; d < DOMAIN_COUNT; d++)
        b += head_drop(p->heads[d]);
    if (p->image)
        gb_scene_image_release(p->image);
    free(p);
    return b;
}
static void patch_state_free_unaccounted(struct patch_state *p)
{
    (void)dispose_patch(p);
}
static void patch_state_acquire(void *owner)
{
    struct patch_state *p = owner;
    if (p && p->references++ == UINT64_MAX)
        abort();
}
static void patch_state_release(void *owner)
{
    struct patch_state *p = owner;
    if (!p || --p->references)
        return;
    struct gb_render_service *s = p->service;
    size_t b = dispose_patch(p);
    if (s) {
        if (s->scene_used < b)
            abort();
        s->scene_used -= b;
    }
}
/* Only objects that disappear after publication credit the replacing scene. */
static size_t old_credit(const struct patch_state *p)
{
    if (!p || p->references != 1)
        return 0;
    size_t b = sizeof(*p);
    for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
        struct overlay_head *h = p->heads[d];
        if (!h || h->refs != 1)
            continue;
        b += h->bytes;
        for (uint32_t j = 0; j < h->count; j++)
            if (h->slots[j].leaf->refs == 1)
                b += h->slots[j].leaf->bytes;
    }
    return b;
}
static const void *find_row(const struct patch_state *p, unsigned d, uint64_t node)
{
    const struct overlay_head *h = p ? p->heads[d] : NULL;
    if (!h)
        return NULL;
    uint32_t lo = 0, hi = h->count;
    uint64_t prefix = node >> LEAF_SHIFT;
    if (h->dense) {
        uint64_t start = h->slots[0].key;
        if (prefix < start || prefix - start >= h->count)
            return NULL;
        lo = (uint32_t)(prefix - start);
    } else
        while (lo < hi) {
            uint32_t m = lo + (hi - lo) / 2;
            if (h->slots[m].key < prefix)
                lo = m + 1;
            else
                hi = m;
        }
    if (lo == h->count || h->slots[lo].key != prefix)
        return NULL;
    const struct overlay_leaf *l = h->slots[lo].leaf;
#ifdef RANK_LEAVES
    uint64_t bit = UINT64_C(1) << (node & 63);
    if (!(l->occupied & bit))
        return NULL;
    return row_at(l, d, __builtin_popcountll(l->occupied & (bit - 1)));
#endif
    lo = 0;
    hi = l->count;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (row_key(row_at(l, d, m)) < node)
            lo = m + 1;
        else
            hi = m;
    }
    return lo < l->count && row_key(row_at(l, d, lo)) == node ? row_at(l, d, lo) : NULL;
}
static const struct patch_text_entry *patch_find_text(const struct patch_state *p, uint64_t n)
{
    return find_row(p, TEXT_ROWS, n);
}
static const struct patch_visual_entry *patch_find_visual(const struct patch_state *p, uint64_t n)
{
    return find_row(p, VISUAL_ROWS, n);
}
static const struct patch_scroll_entry *scroll_at(const struct patch_state *p, uint32_t n)
{
    const struct overlay_head *h = p->heads[SCROLL_ROWS];
    uint32_t a = 0, b = h->count;
    while (a + 1 < b) {
        uint32_t m = a + (b - a) / 2;
        if (h->slots[m].start > n)
            b = m;
        else
            a = m;
    }
    return row_at(h->slots[a].leaf, SCROLL_ROWS, n - h->slots[a].start);
}
static int sort_ref(const void *a, const void *b)
{
    const struct incoming *x = a, *y = b;
    return x->key != y->key ? (x->key > y->key) - (x->key < y->key)
                            : (x->op > y->op) - (x->op < y->op);
}
static int order_refs(struct incoming *a, uint32_t n)
{
    bool ordered = true;
    uint64_t changing = 0;
    for (uint32_t i = 1; i < n; i++) {
        ordered &= a[i - 1].key <= a[i].key;
        changing |= a[i].key ^ a[0].key;
    }
    if (ordered)
        return 0;
#ifdef RADIX_DELTAS
    if (n >= 64) {
        struct incoming *temp = malloc((size_t)n * sizeof(*a));
        if (!temp)
            return -ENOMEM;
        struct incoming *src = a, *dst = temp;
        for (unsigned shift = 0; shift < 64; shift += 8) {
            if (!((changing >> shift) & 255))
                continue;
            size_t hist[256] = {};
            for (uint32_t i = 0; i < n; i++)
                hist[(src[i].key >> shift) & 255]++;
            size_t sum = 0;
            for (unsigned j = 0; j < 256; j++) {
                size_t z = hist[j];
                hist[j] = sum;
                sum += z;
            }
            for (uint32_t i = 0; i < n; i++)
                dst[hist[(src[i].key >> shift) & 255]++] = src[i];
            struct incoming *t = src;
            src = dst;
            dst = t;
        }
        if (src != a)
            memcpy(a, src, (size_t)n * sizeof(*a));
        free(temp);
        return 0;
    }
#endif
    qsort(a, n, sizeof(*a), sort_ref);
    return 0;
}
static bool equal_text(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length &&
           (!a.length || a.data == b.data || !memcmp(a.data, b.data, a.length));
}
/* Each 16-byte range contains complete scalar members of the declared style. Copy
 * their representations into the aligned owner, including inactive fields and padding. */
static inline void store_visual(void *restrict destination, const void *restrict source)
{
    struct gb_visual_style value;
    unsigned char *bytes = destination, *typed = (unsigned char *)&value;
    const unsigned char *wire = source;
    constexpr size_t stride = 2 * alignof(struct gb_visual_style);
    static_assert(sizeof(value) % stride == 0);
    for (size_t offset = 0; offset < sizeof(value); offset += stride) {
        memcpy(typed + offset, wire + offset, stride);
        memcpy(bytes + offset, typed + offset, stride);
    }
}
static int merge_leaf(unsigned d, const struct overlay_leaf *old, const struct incoming *change,
                      uint32_t n, const struct gb_render_patch_op *ops,
                      const struct gb_scene_image *img, uint64_t rev, struct overlay_leaf **out)
{
    size_t count = (old ? old->count : 0), oi = 0, row = 0, usize = row_bytes(d), extra = 0;
    uint32_t ci = 0;
#ifdef RANK_LEAVES
    static_assert(LEAF_SHIFT <= 6);
    uint64_t mask = old ? old->occupied : 0;
    for (uint32_t j = 0; j < n; j++)
        mask |= UINT64_C(1) << (change[j].key & 63);
    count = __builtin_popcountll(mask);
#else
    for (uint32_t j = 0; j < n;) {
        uint64_t k = change[j].key;
        while (old && oi < old->count && row_key(row_at(old, d, oi)) < k)
            oi++;
        count += !old || oi == old->count || row_key(row_at(old, d, oi)) != k;
        do
            j++;
        while (j < n && change[j].key == k);
    }
#endif
    if (count > UINT32_MAX || count > (SIZE_MAX - sizeof(struct overlay_leaf)) / usize)
        return -EOVERFLOW;
    size_t records = count * usize;
    unsigned char *tmp = malloc(records);
    if (!tmp)
        return -ENOMEM;
    oi = 0;
    while ((old && oi < old->count) || ci < n) {
        const void *previous = old && oi < old->count ? row_at(old, d, oi) : NULL;
        uint64_t ok = previous ? row_key(previous) : UINT64_MAX,
                 ck = ci < n ? change[ci].key : UINT64_MAX;
        unsigned char *record = tmp + row++ * usize;
        if (previous && (ci == n || ok < ck)) {
            memcpy(record, previous, usize);
            oi++;
        } else {
            bool has = previous && ok == ck;
            if (has) {
                memcpy(record, previous, usize);
                oi++;
            } else {
                memset(record, 0, usize);
                memcpy(record, &ck, sizeof ck);
            }
            if (d == TEXT_ROWS) {
                struct patch_text_entry *t = (void *)record;
                if (!has) {
                    t->run = *gb_scene_image_text(img, ck);
                    t->content_revision = gb_scene_image_revision(img);
                }
                do {
                    const struct gb_render_patch_op *op = &ops[change[ci].op];
                    if (!equal_text(t->run.text, op->text))
                        t->content_revision = rev;
                    t->run.text = op->text;
                    ci++;
                } while (ci < n && change[ci].key == ck);
            } else if (d == VISUAL_ROWS) {
                struct patch_visual_entry *v = (void *)record;
                do {
                    const struct gb_render_patch_op *op = &ops[change[ci].op];
                    v->background = op->param;
                    if (op->kind == GB_PATCH_VISUAL) {
                        v->has_visual = true;
                        v->visual = (const void *)op->visual.data;
                    } else if (op->flags & GB_PATCH_BG_CLEAR_VISUAL) {
                        v->has_visual = true;
                        v->visual = NULL;
                    }
                    ci++;
                } while (ci < n && change[ci].key == ck);
            } else {
                struct patch_scroll_entry *s = (void *)record;
                do
                    ci++;
                while (ci < n && change[ci].key == ck);
                const struct gb_render_patch_op *op = &ops[change[ci - 1].op];
                s->x = op->scroll.x;
                s->y = op->scroll.y;
            }
        }
        size_t size = d == TEXT_ROWS ? ((struct patch_text_entry *)record)->run.text.length
                      : d == VISUAL_ROWS && ((struct patch_visual_entry *)record)->visual
                          ? sizeof(struct gb_visual_style)
                          : 0;
        if (ckd_add(&extra, extra, size)) {
            free(tmp);
            return -EOVERFLOW;
        }
    }
    size_t total;
    if (ckd_add(&total, records, extra) || ckd_add(&total, total, sizeof(struct overlay_leaf))) {
        free(tmp);
        return -EOVERFLOW;
    }
    struct overlay_leaf *l = malloc(total);
    if (!l) {
        free(tmp);
        return -ENOMEM;
    }
    l->bytes = total;
    l->count = count;
    l->refs = 1;
#ifdef RANK_LEAVES
    l->occupied = mask;
#endif
    unsigned char *payload = l->rows + records;
    for (size_t i = 0; i < count; i++) {
        unsigned char *record = tmp + i * usize;
        if (d == TEXT_ROWS) {
            struct patch_text_entry *t = (void *)record;
            size_t sz = t->run.text.length;
            if (sz) {
                memcpy(payload, t->run.text.data, sz);
                t->run.text.data = payload;
                payload += sz;
            } else
                t->run.text.data = NULL;
        }
        if (d == VISUAL_ROWS) {
            struct patch_visual_entry *v = (void *)record;
            if (v->visual) {
                store_visual(payload, v->visual);
                v->visual = (void *)payload;
                payload += sizeof(struct gb_visual_style);
            }
        }
    }
    memcpy(l->rows, tmp, records);
    free(tmp);
    *out = l;
    return 0;
}
static int construct_head(unsigned d, struct overlay_head *old, const struct incoming *change,
                          uint32_t n, const struct gb_render_patch_op *ops,
                          const struct gb_scene_image *img, uint64_t rev, struct overlay_head **out,
                          size_t *new_bytes)
{
    if (!n) {
        if (old)
            old->refs++;
        *out = old;
        return 0;
    }
    uint32_t oi = 0, ci = 0, oldn = old ? old->count : 0;
    size_t ng = oldn;
    while (ci < n) {
        uint64_t k = change[ci].key >> LEAF_SHIFT;
        while (oi < oldn && old->slots[oi].key < k)
            oi++;
        ng += oi == oldn || old->slots[oi].key != k;
        do
            ci++;
        while (ci < n && (change[ci].key >> LEAF_SHIFT) == k);
    }
    size_t bytes;
    if (ng > UINT32_MAX || ckd_mul(&bytes, ng, sizeof(struct overlay_slot)) ||
        ckd_add(&bytes, bytes, sizeof(struct overlay_head)))
        return -EOVERFLOW;
    struct overlay_head *h = malloc(bytes);
    if (!h)
        return -ENOMEM;
    h->refs = 1;
    h->bytes = bytes;
    h->count = 0;
    h->records = 0;
    if (ckd_add(new_bytes, *new_bytes, bytes)) {
        free(h);
        return -EOVERFLOW;
    }
    oi = ci = 0;
    while (oi < oldn || ci < n) {
        uint64_t ck = ci < n ? (change[ci].key >> LEAF_SHIFT) : UINT64_MAX;
        if (oi < oldn && (ci == n || old->slots[oi].key < ck)) {
            struct overlay_slot s = old->slots[oi++];
            s.leaf->refs++;
            s.start = h->records;
            h->slots[h->count++] = s;
            if (ckd_add(&h->records, h->records, s.leaf->count)) {
                head_drop(h);
                return -EOVERFLOW;
            }
        } else {
            struct overlay_leaf *prior =
                oi < oldn && old->slots[oi].key == ck ? old->slots[oi++].leaf : NULL;
            uint32_t start = ci;
            do
                ci++;
            while (ci < n && (change[ci].key >> LEAF_SHIFT) == ck);
            struct overlay_leaf *l = NULL;
            int r = merge_leaf(d, prior, change + start, ci - start, ops, img, rev, &l);
            if (r) {
                head_drop(h);
                return r;
            }
            if (ckd_add(new_bytes, *new_bytes, l->bytes)) {
                leaf_drop(l);
                head_drop(h);
                return -EOVERFLOW;
            }
            h->slots[h->count++] = (struct overlay_slot){ck, l, h->records};
            if (ckd_add(&h->records, h->records, l->count)) {
                head_drop(h);
                return -EOVERFLOW;
            }
        }
    }
    h->dense = h->slots[h->count - 1].key - h->slots[0].key == h->count - 1;
    *out = h;
    return 0;
}
