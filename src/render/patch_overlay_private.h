/* Immutable GSP overlay directories. Occupancy bit rank identifies an entry in a packed leaf. */
enum { GB_OVERLAY_SHIFT = 6, GB_LARGE_TEXT_SHIFT = 4, GB_LARGE_TEXT_BYTES = 1024 };
enum domain { TEXT_ROWS, VISUAL_ROWS, SCROLL_ROWS, DOMAIN_COUNT };
static inline unsigned domain_shift(unsigned d, unsigned text_shift)
{
    return d == TEXT_ROWS ? text_shift : GB_OVERLAY_SHIFT;
}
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
    return (const unsigned char *)(l + 1) + (size_t)i * row_bytes(d);
}
struct packed_visual {
    uint64_t node;
    uint32_t background, style;
};
struct wide_packed_visual {
    uint64_t node;
    uint32_t background;
    bool has_visual;
    struct gb_visual_style visual;
};
static_assert(sizeof(struct packed_visual) == 16);
static uint32_t patch_count(const struct patch_state *p, unsigned d)
{
    return d == TEXT_ROWS ? p->text_count : d == VISUAL_ROWS ? p->visual_count : p->scroll_count;
}
static bool is_packed(const struct patch_state *p, unsigned d)
{
    return p && (p->packed_mask & (1u << d));
}
/* Public roots own their image and logical domain references. An inline packed segment can
 * outlive those objects when a later snapshot still refers to its bytes. Borrowers all
 * point directly to the original allocation, so lifetime never creates a parent chain. */
static unsigned char *packed_rows(const struct patch_state *p, unsigned d)
{
    const struct patch_state *owner = p->domains[d].owner;
    unsigned char *at = (unsigned char *)(owner + 1);
    if (d == VISUAL_ROWS)
        return at;
    if (owner->owned_mask & (1u << VISUAL_ROWS)) {
        if (owner->wide_visual)
            at += (size_t)owner->visual_count * sizeof(struct wide_packed_visual);
        else
            at += (size_t)owner->visual_count * sizeof(struct packed_visual) +
                  (size_t)owner->packed_styles * sizeof(struct gb_visual_style);
    }
    if (d == TEXT_ROWS && (owner->owned_mask & (1u << SCROLL_ROWS)))
        at += (size_t)owner->scroll_count * sizeof(struct patch_scroll_entry);
    return at;
}
static size_t drop_storage(struct patch_state *owner)
{
    if (--owner->storage_refs)
        return 0;
    size_t bytes = owner->own_bytes;
    free(owner);
    return bytes;
}
static size_t released_storage(const struct patch_state *old, unsigned borrowing)
{
    if (!old || old->references != 1)
        return 0;
    const struct patch_state *sources[DOMAIN_COUNT + 1] = {old};
    unsigned held[DOMAIN_COUNT + 1] = {1}, count = 1;
    bool kept[DOMAIN_COUNT + 1] = {};
    for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
        if (!is_packed(old, d))
            continue;
        const struct patch_state *owner = old->domains[d].owner;
        unsigned i = 0;
        while (i < count && sources[i] != owner)
            i++;
        if (i == count)
            sources[count++] = owner;
        if (owner != old)
            held[i]++;
        if (borrowing & (1u << d))
            kept[i] = true;
    }
    size_t bytes = 0;
    for (unsigned i = 0; i < count; i++)
        if (!kept[i] && sources[i]->storage_refs == held[i])
            bytes += sources[i]->own_bytes;
    return bytes;
}

static size_t compact_stride(const struct patch_state *p, unsigned d)
{
    if (d != VISUAL_ROWS)
        return row_bytes(d);
    return p->domains[d].owner->wide_visual ? sizeof(struct wide_packed_visual)
                                            : sizeof(struct packed_visual);
}
static const void *packed_find(const struct patch_state *p, unsigned d, uint64_t node)
{
    const unsigned char *rows = packed_rows(p, d);
    uint32_t n = patch_count(p, d), lo = 0, hi = n;
    size_t z = compact_stride(p, d);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (row_key(rows + (size_t)mid * z) < node)
            lo = mid + 1;
        else
            hi = mid;
    }
    const void *row = rows + (size_t)lo * z;
    return lo < n && row_key(row) == node ? row : nullptr;
}
static struct patch_visual_entry unpack_visual(const struct patch_state *p, const void *row)
{
    if (p->domains[VISUAL_ROWS].owner->wide_visual) {
        const struct wide_packed_visual *v = row;
        return (struct patch_visual_entry){v->node, v->background, v->has_visual,
                                           v->has_visual ? &v->visual : nullptr};
    }
    const struct packed_visual *v = row;
    const struct gb_visual_style *styles =
        (const void *)(packed_rows(p, VISUAL_ROWS) +
                       (size_t)p->visual_count * sizeof(struct packed_visual));
    return (struct patch_visual_entry){v->node, v->background, v->style != 0,
                                       v->style >= 2 ? styles + (v->style - 2) : nullptr};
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
    size_t b = 0;
    for (unsigned d = 0; d < DOMAIN_COUNT; d++)
        if (!is_packed(p, d))
            b += head_drop(p->domains[d].head);
        else if (!(p->owned_mask & (1u << d)) && p->domains[d].owner)
            b += drop_storage(p->domains[d].owner);
    if (p->image)
        gb_scene_image_release(p->image);
    return b + drop_storage(p);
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
static const void *find_row(const struct patch_state *p, unsigned d, uint64_t node)
{
    if (is_packed(p, d))
        return packed_find(p, d, node);
    const struct overlay_head *h = p ? p->domains[d].head : nullptr;
    if (!h)
        return nullptr;
    uint32_t lo = 0, hi = h->count;
    uint64_t prefix = node >> domain_shift(d, p->text_shift);
    if (h->dense) {
        uint64_t start = h->slots[0].key;
        if (prefix < start || prefix - start >= h->count)
            return nullptr;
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
        return nullptr;
    const struct overlay_leaf *l = h->slots[lo].leaf;
    uint64_t bit = UINT64_C(1) << (node & 63);
    if (!(l->occupied & bit))
        return nullptr;
    return row_at(l, d, stdc_count_ones(l->occupied & (bit - 1)));
}
static const struct patch_text_entry *patch_find_text(const struct patch_state *p, uint64_t n)
{
    return find_row(p, TEXT_ROWS, n);
}
static bool patch_read_visual(const struct patch_state *p, uint64_t node,
                              struct patch_visual_entry *value)
{
    const void *row = find_row(p, VISUAL_ROWS, node);
    if (!row)
        return false;
    *value =
        is_packed(p, VISUAL_ROWS) ? unpack_visual(p, row) : *(const struct patch_visual_entry *)row;
    return true;
}
struct overlay_packet {
    const uint8_t *bytes;
    uint32_t length, counts[DOMAIN_COUNT];
    struct incoming *refs[DOMAIN_COUNT];
    bool unordered[DOMAIN_COUNT];
    uint8_t text_shift;
};
static struct gb_render_patch_op validated_op(const struct overlay_packet *p, uint32_t offset,
                                              uint32_t *next)
{
    uint32_t step;
    struct gb_render_patch_op op = gb_render_patch_op_validated(p->bytes + offset, &step);
    if (next)
        *next = offset + step;
    return op;
}
static unsigned op_domain(unsigned kind)
{
    switch (kind) {
    case GB_PATCH_TEXT:
        return TEXT_ROWS;
    case GB_PATCH_BG:
    case GB_PATCH_VISUAL:
        return VISUAL_ROWS;
    case GB_PATCH_SCROLL:
        return SCROLL_ROWS;
    default:
        return DOMAIN_COUNT;
    }
}
/* The collision-free (node, wire offset) order also preserves repeated writes in the
 * constant-auxiliary-space comparison sort. */
static bool ref_after(struct incoming a, struct incoming b)
{
    return a.key != b.key ? a.key > b.key : a.op > b.op;
}
static void sift_ref(struct incoming *refs, uint32_t n, uint32_t i)
{
    struct incoming value = refs[i];
    while (i < n / 2) {
        uint32_t k = i * 2 + 1;
        if (k + 1 < n && ref_after(refs[k + 1], refs[k]))
            k++;
        if (!ref_after(refs[k], value))
            break;
        refs[i] = refs[k];
        i = k;
    }
    refs[i] = value;
}
static void sort_in_place(struct incoming *a, uint32_t n)
{
    if (n < 2)
        return;
    if (n <= 24) {
        for (uint32_t i = 1; i < n; i++) {
            struct incoming v = a[i];
            uint32_t j = i;
            while (j && ref_after(a[j - 1], v)) {
                a[j] = a[j - 1];
                j--;
            }
            a[j] = v;
        }
        return;
    }
    for (uint32_t i = n / 2; i; i--)
        sift_ref(a, n, i - 1);
    for (uint32_t i = n - 1; i; i--) {
        struct incoming v = a[0];
        a[0] = a[i];
        a[i] = v;
        sift_ref(a, i, 0);
    }
}
struct delta_groups {
    const struct overlay_packet *packet;
    unsigned domain;
    bool reverse, started;
    uint32_t at, begin, end;
    uint64_t prefix, occupied;
};
static bool next_delta_group(struct delta_groups *it)
{
    const struct overlay_packet *p = it->packet;
    uint32_t n = p->counts[it->domain];
    if (!n)
        return false;
    const struct incoming *a = p->refs[it->domain];
    if (a) {
        if (!it->started)
            it->at = it->reverse ? n : 0;
        if (it->reverse ? it->at == 0 : it->at == n)
            return false;
        uint32_t at = it->at;
        uint64_t key = a[it->reverse ? at - 1 : at].key >>
                       domain_shift(it->domain, it->packet->text_shift),
                 mask = 0;
        if (it->reverse) {
            it->end = at;
            do {
                at--;
                mask |= UINT64_C(1) << (a[at].key & 63);
            } while (at &&
                     a[at - 1].key >> domain_shift(it->domain, it->packet->text_shift) == key);
            it->begin = at;
        } else {
            it->begin = at;
            do {
                mask |= UINT64_C(1) << (a[at].key & 63);
                at++;
            } while (at < n &&
                     a[at].key >> domain_shift(it->domain, it->packet->text_shift) == key);
            it->end = at;
        }
        it->started = true;
        it->at = at;
        it->prefix = key;
        it->occupied = mask;
        return true;
    }
    if (!p->unordered[it->domain] && !it->reverse) {
        uint32_t at = it->started ? it->at : GB_RENDER_PATCH_BYTES;
        bool found = false;
        uint64_t key = 0, mask = 0;
        while (at < p->length) {
            uint32_t start = at;
            struct gb_render_patch_op op = validated_op(p, at, &at);
            if (op_domain(op.kind) != it->domain)
                continue;
            uint64_t next = op.node >> domain_shift(it->domain, it->packet->text_shift);
            if (found && next != key) {
                at = start;
                break;
            }
            if (!found) {
                found = true;
                key = next;
                it->begin = start;
            }
            mask |= UINT64_C(1) << (op.node & 63);
        }
        if (found) {
            it->at = it->end = at;
            it->started = true;
            it->prefix = key;
            it->occupied = mask;
        }
        return found;
    }
    /* The caller may have no workspace available for a packet index. The input is immutable.
     * Replaying it finds one occupied key range at a time and preserves every valid payload. */
    bool found = false;
    uint64_t best = 0, mask = 0;
    for (uint32_t at = GB_RENDER_PATCH_BYTES; at < p->length;) {
        struct gb_render_patch_op op = validated_op(p, at, &at);
        if (op_domain(op.kind) != it->domain)
            continue;
        uint64_t key = op.node >> domain_shift(it->domain, it->packet->text_shift);
        if (it->started && (it->reverse ? key >= it->prefix : key <= it->prefix))
            continue;
        if (!found || (it->reverse ? key > best : key < best)) {
            found = true;
            best = key;
            mask = 0;
        }
        if (key == best)
            mask |= UINT64_C(1) << (op.node & 63);
    }
    if (found) {
        it->started = true;
        it->prefix = best;
        it->occupied = mask;
    }
    return found;
}
static bool next_touched(struct delta_groups *it, uint64_t *node)
{
    if (!it->occupied && !next_delta_group(it))
        return false;
    unsigned ord =
        it->reverse ? 63u - stdc_leading_zeros(it->occupied) : stdc_trailing_zeros(it->occupied);
    it->occupied &= ~(UINT64_C(1) << ord);
    *node = (it->prefix << domain_shift(it->domain, it->packet->text_shift)) |
            (ord & ((1u << domain_shift(it->domain, it->packet->text_shift)) - 1));
    return true;
}

static void order_refs(struct incoming *a, uint32_t n, size_t workspace)
{
    bool ordered = true;
    uint64_t changing = 0;
    for (uint32_t i = 1; i < n; i++) {
        ordered &= a[i - 1].key <= a[i].key;
        changing |= a[i].key ^ a[0].key;
    }
    if (ordered)
        return;
    if (n >= 64 && n <= workspace / sizeof(*a)) {
        struct incoming *temp = malloc((size_t)n * sizeof(*a));
        if (!temp) {
            sort_in_place(a, n);
            return;
        }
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
        return;
    }
    sort_in_place(a, n);
    return;
}
static bool equal_text(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length &&
           (!a.length || a.data == b.data || !memcmp(a.data, b.data, a.length));
}
/* The same ordered group merge measures either representation and then produces it.
 * An untouched ranked page is represented by its existing immutable leaf throughout. */
union overlay_rows {
    struct patch_text_entry text[64];
    struct patch_visual_entry visual[64];
    struct patch_scroll_entry scroll[64];
};
struct overlay_plan {
    uint32_t groups, records;
    size_t rank_bytes, packed_bytes, rank_credit, packed_credit;
    size_t payload;
    bool share_head, wide;
};
struct overlay_build {
    struct overlay_head *head;
    struct patch_state *packed;
    unsigned char *rows, *payload;
    uint32_t written, style;
};
static size_t row_payload(unsigned d, const void *row)
{
    if (d == TEXT_ROWS)
        return ((const struct patch_text_entry *)row)->run.text.length;
    return d == VISUAL_ROWS && ((const struct patch_visual_entry *)row)->visual
               ? sizeof(struct gb_visual_style)
               : 0;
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
static void write_row(unsigned d, void *destination, const void *source, unsigned char **payload)
{
    memcpy(destination, source, row_bytes(d));
    if (d == TEXT_ROWS) {
        struct patch_text_entry *t = destination;
        if (t->run.text.length) {
            memcpy(*payload, t->run.text.data, t->run.text.length);
            t->run.text.data = *payload;
            *payload += t->run.text.length;
        } else
            t->run.text.data = nullptr;
    } else if (d == VISUAL_ROWS) {
        struct patch_visual_entry *v = destination;
        if (v->visual) {
            store_visual(*payload, v->visual);
            v->visual = (const void *)*payload;
            *payload += sizeof(struct gb_visual_style);
        }
    }
}
static void fold_one(unsigned d, void *record, bool existed, const struct gb_render_patch_op *op,
                     const struct gb_scene_image *image, uint64_t revision)
{
    if (!existed) {
        memset(record, 0, row_bytes(d));
        memcpy(record, &op->node, sizeof(op->node));
    }
    if (d == TEXT_ROWS) {
        struct patch_text_entry *t = record;
        if (!existed) {
            t->run = *gb_scene_image_text(image, op->node);
            t->content_revision = gb_scene_image_revision(image);
        }
        if (!equal_text(t->run.text, op->text))
            t->content_revision = revision;
        t->run.text = op->text;
    } else if (d == VISUAL_ROWS) {
        struct patch_visual_entry *v = record;
        v->background = op->param;
        if (op->kind == GB_PATCH_VISUAL) {
            v->has_visual = true;
            v->visual = (const void *)op->visual.data;
        } else if (op->flags & GB_PATCH_BG_CLEAR_VISUAL) {
            v->has_visual = true;
            v->visual = nullptr;
        }
    } else {
        struct patch_scroll_entry *s = record;
        s->x = op->scroll.x;
        s->y = op->scroll.y;
    }
}
static void apply_group_op(unsigned d, unsigned char *scratch, uint64_t *mask,
                           const struct gb_render_patch_op *op, const struct gb_scene_image *img,
                           uint64_t rev)
{
    unsigned ord = op->node & 63;
    uint64_t bit = UINT64_C(1) << ord;
    fold_one(d, scratch + (size_t)ord * row_bytes(d), (*mask & bit) != 0, op, img, rev);
    *mask |= bit;
}

static void write_packed_group(unsigned d, struct overlay_build *b, const unsigned char *rows,
                               uint32_t n)
{
    size_t rsize = row_bytes(d), stride = compact_stride(b->packed, d);
    for (uint32_t i = 0; i < n; i++, b->written++) {
        const void *row = rows + (size_t)i * rsize;
        void *dst = b->rows + (size_t)b->written * stride;
        if (d != VISUAL_ROWS) {
            write_row(d, dst, row, &b->payload);
            continue;
        }
        const struct patch_visual_entry *v = row;
        if (b->packed->wide_visual) {
            struct wide_packed_visual *w = dst;
            *w = (struct wide_packed_visual){
                .node = v->node, .background = v->background, .has_visual = v->has_visual};
            if (v->visual)
                store_visual(&w->visual, v->visual);
            else if (v->has_visual)
                w->visual = gb_visual_style_default();
        } else {
            struct packed_visual *w = dst;
            *w = (struct packed_visual){v->node, v->background,
                                        !v->has_visual ? 0u
                                        : !v->visual   ? 1u
                                                       : 2u + b->style++};
            if (v->visual) {
                store_visual(b->payload, v->visual);
                b->payload += sizeof(struct gb_visual_style);
            }
        }
    }
}
static int visit_group(unsigned d, uint64_t prefix, struct overlay_leaf *prior, bool shared,
                       bool old_unique, const unsigned char *rows, uint32_t count, uint64_t mask,
                       size_t extra, struct overlay_plan *plan, struct overlay_build *build)
{
    size_t size = sizeof(struct overlay_leaf);
    if (ckd_add(&size, size, (size_t)count * row_bytes(d)) || ckd_add(&size, size, extra))
        return -EOVERFLOW;
    if (!build) {
        if (ckd_add(&plan->groups, plan->groups, 1) ||
            ckd_add(&plan->records, plan->records, count) ||
            ckd_add(&plan->payload, plan->payload, extra))
            return -EOVERFLOW;
        if (!shared && ckd_add(&plan->rank_bytes, plan->rank_bytes, size))
            return -EOVERFLOW;
        if (old_unique && prior && prior->refs == 1) {
            plan->packed_credit += prior->bytes;
            if (!shared)
                plan->rank_credit += prior->bytes;
        }
    } else if (build->packed)
        write_packed_group(d, build, rows, count);
    else {
        struct overlay_leaf *l = prior;
        if (shared) {
            if (l->refs++ == UINT64_MAX)
                abort();
        } else {
            l = malloc(size);
            if (!l)
                return -ENOMEM;
            *l = (struct overlay_leaf){.refs = 1, .bytes = size, .occupied = mask, .count = count};
            unsigned char *data = (void *)(l + 1);
            unsigned char *payload = data + (size_t)count * row_bytes(d);
            for (uint32_t i = 0; i < count; i++)
                write_row(d, data + (size_t)i * row_bytes(d), rows + (size_t)i * row_bytes(d),
                          &payload);
        }
        struct overlay_head *h = build->head;
        h->slots[h->count++] = (struct overlay_slot){prefix, l};
    }
    return 0;
}
static int walk_overlay(unsigned d, const struct patch_state *old,
                        const struct overlay_packet *packet, const struct gb_scene_image *img,
                        uint64_t rev, struct overlay_plan *plan, struct overlay_build *build)
{
    bool packed = is_packed(old, d);
    struct overlay_head *prev = old && !packed ? old->domains[d].head : nullptr;
    uint32_t old_count = packed ? patch_count(old, d) : prev ? prev->count : 0;
    bool unique = old && old->references == 1 && prev && prev->refs == 1;
    if (!build) {
        plan->share_head = !packet->counts[d] && !packed;
        if (unique) {
            plan->packed_credit = prev->bytes;
            if (!plan->share_head)
                plan->rank_credit = prev->bytes;
        }
    }
    size_t stride = packed ? compact_stride(old, d) : 0, rs = row_bytes(d);
    const unsigned char *prior_rows = packed ? packed_rows(old, d) : nullptr;
    struct delta_groups it = {.packet = packet, .domain = d};
    bool changes = next_delta_group(&it);
    uint32_t oi = 0;
    while (oi < old_count || changes) {
        uint64_t old_prefix = oi == old_count ? UINT64_MAX
                              : packed        ? row_key(prior_rows + (size_t)oi * stride) >>
                                             domain_shift(d, packet->text_shift)
                                       : prev->slots[oi].key;
        uint64_t new_prefix = changes ? it.prefix : UINT64_MAX,
                 prefix = old_prefix < new_prefix ? old_prefix : new_prefix;
        uint32_t old_begin = oi, old_n = 0;
        struct overlay_leaf *prior = nullptr;
        if (old_prefix == prefix) {
            if (packed) {
                do
                    oi++;
                while (oi < old_count && (row_key(prior_rows + (size_t)oi * stride) >>
                                          domain_shift(d, packet->text_shift)) == prefix);
                old_n = oi - old_begin;
            } else {
                prior = prev->slots[oi++].leaf;
                old_n = prior->count;
            }
        }
        if (new_prefix != prefix && prior) {
            size_t extra = prior->bytes - sizeof(*prior) - (size_t)prior->count * rs;
            int r = visit_group(d, prefix, prior, true, unique, (const unsigned char *)(prior + 1),
                                prior->count, prior->occupied, extra, plan, build);
            if (r)
                return r;
            continue;
        }
        union overlay_rows storage;
        unsigned char *rows = d == TEXT_ROWS     ? (void *)&storage.text
                              : d == VISUAL_ROWS ? (void *)&storage.visual
                                                 : (void *)&storage.scroll;
        uint64_t mask = 0;
        if (prior && (prior->occupied & (prior->occupied + 1)) == 0) {
            mask = prior->occupied;
            memcpy(rows, (const unsigned char *)(prior + 1), (size_t)prior->count * rs);
        } else
            for (uint32_t j = 0; j < old_n; j++) {
                const void *src =
                    packed ? prior_rows + (size_t)(old_begin + j) * stride : row_at(prior, d, j);
                unsigned ord = row_key(src) & 63;
                mask |= UINT64_C(1) << ord;
                void *dst = rows + (size_t)ord * rs;
                if (packed && d == VISUAL_ROWS)
                    *(struct patch_visual_entry *)dst = unpack_visual(old, src);
                else
                    memcpy(dst, src, rs);
            }
        if (new_prefix == prefix) {
            if (packet->refs[d]) {
                for (uint32_t j = it.begin; j < it.end; j++) {
                    struct gb_render_patch_op op =
                        validated_op(packet, packet->refs[d][j].op, nullptr);
                    apply_group_op(d, rows, &mask, &op, img, rev);
                }
            } else
                for (uint32_t at = packet->unordered[d] ? GB_RENDER_PATCH_BYTES : it.begin,
                              end = packet->unordered[d] ? packet->length : it.end;
                     at < end;) {
                    struct gb_render_patch_op op = validated_op(packet, at, &at);
                    if (op_domain(op.kind) == d &&
                        op.node >> domain_shift(d, packet->text_shift) == prefix)
                        apply_group_op(d, rows, &mask, &op, img, rev);
                }
            changes = next_delta_group(&it);
        }
        uint32_t count = 0;
        size_t extra = 0;
        for (uint64_t bits = mask; bits; bits &= bits - 1) {
            unsigned ord = stdc_trailing_zeros(bits);
            void *src = rows + (size_t)ord * rs;
            if (ckd_add(&extra, extra, row_payload(d, src)))
                return -EOVERFLOW;
            if (ord != count)
                memcpy(rows + (size_t)count * rs, src, rs);
            count++;
        }
        int r = visit_group(d, prefix, prior, false, unique, rows, count, mask, extra, plan, build);
        if (r)
            return r;
    }
    if (!build && plan->groups) {
        size_t head_bytes;
        if (!plan->share_head && (ckd_mul(&head_bytes, plan->groups, sizeof(struct overlay_slot)) ||
                                  ckd_add(&head_bytes, head_bytes, sizeof(struct overlay_head)) ||
                                  ckd_add(&plan->rank_bytes, plan->rank_bytes, head_bytes)))
            return -EOVERFLOW;
        size_t extra = plan->payload, z = row_bytes(d);
        if (d == VISUAL_ROWS) {
            plan->wide = extra / sizeof(struct gb_visual_style) > UINT32_MAX - 1u;
            z = plan->wide ? sizeof(struct wide_packed_visual) : sizeof(struct packed_visual);
            if (plan->wide)
                extra = 0;
        }
        if (ckd_mul(&plan->packed_bytes, plan->records, z) ||
            ckd_add(&plan->packed_bytes, plan->packed_bytes, extra))
            return -EOVERFLOW;
    }
    return 0;
}
static bool delta_fits(const struct gb_render_service *s, size_t credit, size_t charge)
{
    size_t retained = scene_bytes(s) - credit;
    return retained <= s->scene_limit && charge <= s->scene_limit - retained;
}
static int plan_and_stage(struct gb_render_service *s, const struct patch_state *old,
                          const struct overlay_packet *packet, struct gb_scene_image *img,
                          uint64_t rev, size_t *dirty, size_t dirty_minimum,
                          struct patch_state **out, size_t *charged, size_t *freed)
{
    const uint32_t *counts = packet->counts;
    struct overlay_plan plans[DOMAIN_COUNT] = {};
    unsigned can_borrow = 0, borrow = 0, mask = 0;
    size_t rank = sizeof(struct patch_state), credit = 0, own = sizeof(struct patch_state);
    for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
        if (!counts[d]) {
            if (is_packed(old, d))
                can_borrow |= 1u << d;
            continue;
        }
        int r = walk_overlay(d, old, packet, img, rev, plans + d, nullptr);
        if (r)
            return r;
        if (ckd_add(&rank, rank, plans[d].rank_bytes))
            return -EOVERFLOW;
        credit += plans[d].rank_credit;
    }
    borrow = can_borrow;
    credit += released_storage(old, borrow);
    size_t add;
    if (ckd_add(&add, rank, *dirty))
        return -EOVERFLOW;
    if (!delta_fits(s, 0, add) && !delta_fits(s, credit, add)) {
        /* Root-owned packed segments may share one allocation. The three domains span at
         * most eight ways to borrow old storage. For each way, ranked versus packed cost
         * separates by domain, including precisely the prior pages that will disappear. */
        for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
            if (!counts[d] && old && (is_packed(old, d) || old->domains[d].head)) {
                int r = walk_overlay(d, old, packet, img, rev, plans + d, nullptr);
                if (r)
                    return r;
            }
        }
        bool found = false;
        size_t best = 0;
        for (unsigned borrowing = can_borrow;; borrowing = (borrowing - 1u) & can_borrow) {
            size_t alloc = sizeof(struct patch_state), root = sizeof(struct patch_state);
            size_t freeable = released_storage(old, borrowing);
            unsigned compact = 0;
            bool overflow = false;
            for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
                if (borrowing & (1u << d))
                    continue;
                struct overlay_plan *p = plans + d;
                size_t gain = p->packed_credit - p->rank_credit;
                if (p->packed_bytes < p->rank_bytes || p->packed_bytes - p->rank_bytes < gain) {
                    compact |= 1u << d;
                    freeable += p->packed_credit;
                    overflow |= ckd_add(&root, root, p->packed_bytes);
                    overflow |= ckd_add(&alloc, alloc, p->packed_bytes);
                } else {
                    freeable += p->rank_credit;
                    overflow |= ckd_add(&alloc, alloc, p->rank_bytes);
                }
            }
            size_t after;
            overflow |= ckd_add(&after, scene_bytes(s) - freeable, alloc);
            if (!overflow && (!found || after < best)) {
                found = true;
                best = after;
                mask = compact;
                borrow = borrowing;
                own = root;
                rank = alloc;
                credit = freeable;
            }
            if (!borrowing)
                break;
        }
        if (!found)
            return -EOVERFLOW;
        if (ckd_add(&add, rank, *dirty) || !delta_fits(s, credit, add))
            *dirty = dirty_minimum;
        if (ckd_add(&add, rank, *dirty))
            return -EOVERFLOW;
        while (!delta_fits(s, credit, add))
            if (!gb_renderer_reclaim_pixels(s->renderer))
                return -ENOSPC;
    }
    struct patch_state *p = calloc(1, own);
    if (!p)
        return -ENOMEM;
    p->references = 1;
    p->text_shift = packet->text_shift;
    p->storage_refs = 1;
    p->own_bytes = own;
    p->packed_mask = mask | borrow;
    p->owned_mask = mask;
    p->service = s;
    p->image = img;
    p->wide_visual = plans[VISUAL_ROWS].wide;
    p->packed_styles = plans[VISUAL_ROWS].payload / sizeof(struct gb_visual_style);
    gb_scene_image_acquire(img);
    *out = p;
    for (unsigned d = 0; d < DOMAIN_COUNT; d++) {
        if (!counts[d] && old)
            plans[d].records = patch_count(old, d);
        if (borrow & (1u << d)) {
            struct patch_state *owner = old->domains[d].owner;
            if (owner->storage_refs++ == UINT64_MAX)
                abort();
            p->domains[d].owner = owner;
        } else if (mask & (1u << d))
            p->domains[d].owner = p;
    }
    p->text_count = plans[TEXT_ROWS].records;
    p->visual_count = plans[VISUAL_ROWS].records;
    p->scroll_count = plans[SCROLL_ROWS].records;
    unsigned char *base = (unsigned char *)(p + 1);
    const unsigned order[] = {VISUAL_ROWS, SCROLL_ROWS, TEXT_ROWS};
    for (unsigned i = 0; i < DOMAIN_COUNT; i++) {
        unsigned d = order[i];
        struct overlay_plan *plan = plans + d;
        if (!plan->records || (borrow & (1u << d)))
            continue;
        struct overlay_build builder = {};
        if (is_packed(p, d)) {
            if (base != packed_rows(p, d))
                abort();
            builder.packed = p;
            builder.rows = base;
            builder.payload = base + (size_t)plan->records * compact_stride(p, d);
            base += plan->packed_bytes;
        } else if (!counts[d] && !is_packed(old, d)) {
            struct overlay_head *h = old->domains[d].head;
            if (h->refs++ == UINT64_MAX)
                abort();
            p->domains[d].head = h;
            continue;
        } else {
            size_t bytes =
                sizeof(struct overlay_head) + (size_t)plan->groups * sizeof(struct overlay_slot);
            struct overlay_head *h = calloc(1, bytes);
            if (!h)
                return -ENOMEM;
            h->refs = 1;
            h->bytes = bytes;
            h->records = plan->records;
            builder.head = p->domains[d].head = h;
        }
        int r = walk_overlay(d, old, packet, img, rev, plan, &builder);
        if (r)
            return r;
        if (builder.head) {
            struct overlay_head *h = builder.head;
            h->dense = h->slots[h->count - 1].key - h->slots[0].key == h->count - 1;
        }
    }
    *charged = rank;
    *freed = credit;
    return 0;
}
