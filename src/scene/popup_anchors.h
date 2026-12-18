static size_t popup_storage(const struct popup_index *p)
{
    return sizeof(*p) + (size_t)p->capacity * (p->wide ? 8u : 4u);
}
static uint64_t popup_at(const struct popup_index *p, uint64_t at)
{
    if (p->wide) {
        uint64_t v;
        memcpy(&v, p->ordinals + at * 8, 8);
        return v;
    }
    uint32_t v;
    memcpy(&v, p->ordinals + at * 4, 4);
    return v;
}
static void popup_set(struct popup_index *p, uint64_t at, uint64_t v)
{
    if (p->wide)
        memcpy(p->ordinals + at * 8, &v, 8);
    else {
        uint32_t narrow = (uint32_t)v;
        memcpy(p->ordinals + at * 4, &narrow, 4);
    }
}
static int popup_append(struct gb_view_topology *t, uint64_t node)
{
    struct popup_index *p = t->popup_index;
    uint64_t count = p ? p->count : 0;
    bool wide = node > UINT32_MAX || (p && p->wide);
    if (!p || count == p->capacity || wide != p->wide) {
        struct view_memory *m = t->memory;
        size_t old = p ? popup_storage(p) : 0, room = m->limit - (m->used - old);
        size_t width = wide ? 8u : 4u;
        uint64_t maximum = room > sizeof(*p) ? (room - sizeof(*p)) / width : 0;
        if (count >= maximum)
            return -ENOSPC;
        uint64_t cap = p ? p->capacity : 4;
        if (count == cap)
            cap = cap <= maximum / 2 ? cap * 2 : maximum;
        if (cap > maximum)
            cap = maximum;
        size_t bytes = sizeof(*p) + (size_t)cap * width;
        bool widening = p && !p->wide && wide;
        struct popup_index *grown = realloc(p, bytes);
        if (!grown)
            return -ENOMEM;
        p = grown;
        t->popup_index = p;
        if (!old) {
            p->count = 0;
            p->misses = 0;
            p->unordered = false;
        }
        if (widening) {
            /* Backwards expansion preserves all narrow ordinals in place. */
            for (uint64_t i = count; i--;) {
                uint32_t n;
                memcpy(&n, p->ordinals + i * 4, 4);
                uint64_t v = n;
                memcpy(p->ordinals + i * 8, &v, 8);
            }
        }
        p->capacity = cap;
        p->wide = wide;
        m->used = m->used - old + bytes;
        if (m->used > m->peak)
            m->peak = m->used;
    }
    if (count && !p->unordered)
        p->unordered = t->nodes[popup_at(p, count - 1)].identity > t->nodes[node].identity;
    popup_set(p, count, node);
    ++p->count;
    return 0;
}
#define GB_POPUP_SORT_IMPL(NAME, INTRO, SIFT, T)                                                   \
    static void SIFT(const struct gb_view_node *restrict nodes, T *restrict a, uint64_t at,        \
                     uint64_t count, T v)                                                          \
    {                                                                                              \
        uint64_t key = nodes[v].identity;                                                          \
        while (at < count / 2) {                                                                   \
            uint64_t child = at * 2 + 1;                                                           \
            T best = a[child];                                                                     \
            if (child + 1 < count) {                                                               \
                T other = a[child + 1];                                                            \
                if (nodes[other].identity > nodes[best].identity) {                                \
                    best = other;                                                                  \
                    ++child;                                                                       \
                }                                                                                  \
            }                                                                                      \
            if (key >= nodes[best].identity)                                                       \
                break;                                                                             \
            a[at] = best;                                                                          \
            at = child;                                                                            \
        }                                                                                          \
        a[at] = v;                                                                                 \
    }                                                                                              \
    static void INTRO(const struct gb_view_node *restrict nodes, T *restrict a, uint64_t count)    \
    {                                                                                              \
        if (count <= 1)                                                                            \
            return;                                                                                \
        struct {                                                                                   \
            uint64_t lo, hi;                                                                       \
            unsigned depth;                                                                        \
        } stack[64];                                                                               \
        unsigned sp = 0, depth = 2u * (64u - (unsigned)stdc_leading_zeros(count));                 \
        uint64_t lo = 0, hi = count;                                                               \
        for (;;) {                                                                                 \
            while (hi - lo > 16) {                                                                 \
                bool sorted = true;                                                                \
                uint64_t prev = nodes[a[lo]].identity;                                             \
                for (uint64_t k = lo + 1; k < hi; ++k) {                                           \
                    uint64_t cur = nodes[a[k]].identity;                                           \
                    if (cur < prev) {                                                              \
                        sorted = false;                                                            \
                        break;                                                                     \
                    }                                                                              \
                    prev = cur;                                                                    \
                }                                                                                  \
                if (sorted) {                                                                      \
                    lo = hi;                                                                       \
                    break;                                                                         \
                }                                                                                  \
                if (!depth) {                                                                      \
                    uint64_t len = hi - lo;                                                        \
                    for (uint64_t at = len / 2; at--;)                                             \
                        SIFT(nodes, a + lo, at, len, a[lo + at]);                                  \
                    for (uint64_t end = len; end > 1;) {                                           \
                        T v = a[lo + --end];                                                       \
                        a[lo + end] = a[lo];                                                       \
                        SIFT(nodes, a + lo, 0, end, v);                                            \
                    }                                                                              \
                    lo = hi;                                                                       \
                    break;                                                                         \
                }                                                                                  \
                --depth;                                                                           \
                uint64_t mid = lo + (hi - lo) / 2, last = hi - 1;                                  \
                if (nodes[a[mid]].identity < nodes[a[lo]].identity) {                              \
                    T tmp = a[lo];                                                                 \
                    a[lo] = a[mid];                                                                \
                    a[mid] = tmp;                                                                  \
                }                                                                                  \
                if (nodes[a[last]].identity < nodes[a[mid]].identity) {                            \
                    T tmp = a[mid];                                                                \
                    a[mid] = a[last];                                                              \
                    a[last] = tmp;                                                                 \
                    if (nodes[a[mid]].identity < nodes[a[lo]].identity) {                          \
                        T t2 = a[lo];                                                              \
                        a[lo] = a[mid];                                                            \
                        a[mid] = t2;                                                               \
                    }                                                                              \
                }                                                                                  \
                uint64_t pivot = nodes[a[mid]].identity, i = lo, j = last;                         \
                for (;;) {                                                                         \
                    while (nodes[a[++i]].identity < pivot) {                                       \
                    }                                                                              \
                    while (nodes[a[--j]].identity > pivot) {                                       \
                    }                                                                              \
                    if (i >= j)                                                                    \
                        break;                                                                     \
                    T tmp = a[i];                                                                  \
                    a[i] = a[j];                                                                   \
                    a[j] = tmp;                                                                    \
                }                                                                                  \
                uint64_t split = j + 1;                                                            \
                if (split - lo > hi - split) {                                                     \
                    stack[sp].lo = lo;                                                             \
                    stack[sp].hi = split;                                                          \
                    stack[sp++].depth = depth;                                                     \
                    lo = split;                                                                    \
                } else {                                                                           \
                    stack[sp].lo = split;                                                          \
                    stack[sp].hi = hi;                                                             \
                    stack[sp++].depth = depth;                                                     \
                    hi = split;                                                                    \
                }                                                                                  \
            }                                                                                      \
            for (uint64_t i = lo + 1; i < hi; ++i) {                                               \
                T v = a[i];                                                                        \
                uint64_t key = nodes[v].identity, hole = i;                                        \
                while (hole > lo && nodes[a[hole - 1]].identity > key) {                           \
                    a[hole] = a[hole - 1];                                                         \
                    --hole;                                                                        \
                }                                                                                  \
                a[hole] = v;                                                                       \
            }                                                                                      \
            if (!sp)                                                                               \
                break;                                                                             \
            --sp;                                                                                  \
            lo = stack[sp].lo;                                                                     \
            hi = stack[sp].hi;                                                                     \
            depth = stack[sp].depth;                                                               \
        }                                                                                          \
    }                                                                                              \
    static void NAME(const struct gb_view_node *restrict nodes, T *restrict a, uint64_t count)     \
    {                                                                                              \
        if (count <= 1)                                                                            \
            return;                                                                                \
        /* Surviving repeat rows retain ascending epochs while newly inserted rows                 \
         * carry higher monotonic epochs. Extract up to 1024 interleaved spikes in                 \
         * one streaming pass; fall back losslessly to introsort on general permutations. */       \
        T high[1024];                                                                              \
        uint64_t write = 0, hcount = 0, prev_key = 0;                                              \
        for (uint64_t i = 0; i < count; ++i) {                                                     \
            T v = a[i];                                                                            \
            uint64_t key = nodes[v].identity;                                                      \
            if (!write || key >= prev_key) {                                                       \
                a[write++] = v;                                                                    \
                prev_key = key;                                                                    \
            } else if (hcount < 1024 && (write == 1 || key >= nodes[a[write - 2]].identity)) {     \
                high[hcount++] = a[write - 1];                                                     \
                a[write - 1] = v;                                                                  \
                prev_key = key;                                                                    \
            } else {                                                                               \
                memcpy(a + write, high, (size_t)hcount * sizeof(T));                               \
                INTRO(nodes, a, count);                                                            \
                return;                                                                            \
            }                                                                                      \
        }                                                                                          \
        if (!hcount)                                                                               \
            return;                                                                                \
        INTRO(nodes, high, hcount);                                                                \
        if (nodes[a[write - 1]].identity <= nodes[high[0]].identity) {                             \
            memcpy(a + write, high, (size_t)hcount * sizeof(T));                                   \
            return;                                                                                \
        }                                                                                          \
        uint64_t out = count, p1 = write, p2 = hcount;                                             \
        while (p2) {                                                                               \
            if (p1 && nodes[a[p1 - 1]].identity > nodes[high[p2 - 1]].identity)                    \
                a[--out] = a[--p1];                                                                \
            else                                                                                   \
                a[--out] = high[--p2];                                                             \
        }                                                                                          \
    }
GB_POPUP_SORT_IMPL(popup_sort_u32, popup_intro_u32, popup_sift_u32, uint32_t)
GB_POPUP_SORT_IMPL(popup_sort_u64, popup_intro_u64, popup_sift_u64, uint64_t)
#undef GB_POPUP_SORT_IMPL
static void popup_sort(const struct gb_view_topology *t, struct popup_index *p)
{
    if (p->wide)
        popup_sort_u64(t->nodes, (uint64_t *)p->ordinals, p->count);
    else
        popup_sort_u32(t->nodes, (uint32_t *)p->ordinals, p->count);
    p->unordered = false;
}
static int popup_scan(const struct gb_view_topology *t, const struct popup_index *p, uint64_t id,
                      uint64_t *node)
{
    const struct gb_view_node *restrict nodes = t->nodes;
    uint64_t count = p->count;
    if (p->wide) {
        const uint64_t *restrict a = (const uint64_t *)p->ordinals;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t n = a[i];
            if (nodes[n].identity == id) {
                *node = n;
                return 0;
            }
        }
    } else {
        const uint32_t *restrict a = (const uint32_t *)p->ordinals;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t n = a[i];
            if (nodes[n].identity == id) {
                *node = n;
                return 0;
            }
        }
    }
    return -ESTALE;
}
static int popup_find(const struct gb_view_topology *t, uint64_t id, uint64_t *node)
{
    struct popup_index *p = t->popup_index;
    if (!p)
        return -ESTALE;
    if (p->unordered) {
        if (p->count <= 16 || p->misses < 2) {
            ++p->misses;
            return popup_scan(t, p, id, node);
        }
        popup_sort(t, p);
    }
    const struct gb_view_node *restrict nodes = t->nodes;
    uint64_t low = 0, high = p->count;
    if (p->wide) {
        const uint64_t *restrict a = (const uint64_t *)p->ordinals;
        while (low < high) {
            uint64_t mid = low + (high - low) / 2, n = a[mid], key = nodes[n].identity;
            if (key == id) {
                *node = n;
                return 0;
            }
            if (key < id)
                low = mid + 1;
            else
                high = mid;
        }
    } else {
        const uint32_t *restrict a = (const uint32_t *)p->ordinals;
        while (low < high) {
            uint64_t mid = low + (high - low) / 2, n = a[mid], key = nodes[n].identity;
            if (key == id) {
                *node = n;
                return 0;
            }
            if (key < id)
                low = mid + 1;
            else
                high = mid;
        }
    }
    return -ESTALE;
}
