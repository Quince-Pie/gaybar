/* Each multishot operation publishes fixed eight-byte eventfd counters. The
 * CQ consumer copies their values into its existing event records before
 * recycling the selected buffers. Only this thread publishes the buffer tail. */
struct gb_counter_group {
    struct gb_counter_group *next;
    struct io_uring_buf_ring *ring;
    uint64_t *values;
    size_t mapping;
    uint32_t entries, reserved;
    uint16_t id, tail;
};
static void counter_buffer(struct gb_counter_group *g, uint16_t id, bool initialize)
{
    struct io_uring_buf *b = &g->ring->bufs[g->tail & (g->entries - 1)];
    if (initialize || b->bid != id) {
        b->addr = (uintptr_t)(g->values + id);
        b->len = sizeof(uint64_t);
        b->bid = id;
    }
    ++g->tail;
}
static int counter_group(struct gb_reactor *r, uint32_t burst, struct gb_counter_group **out)
{
    if (!burst || burst > 32768)
        return burst ? -E2BIG : -EINVAL;
    for (struct gb_counter_group *g = r->counter_groups; g; g = g->next)
        if (burst < g->entries - g->reserved ||
            (burst == 32768 && !g->reserved && g->entries == 32768)) {
            *out = g;
            return 0;
        }
    if (r->counter_ids > UINT16_MAX)
        return -ENOSPC;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)))
        return -EINVAL;
    size_t unit = (size_t)page / sizeof(struct io_uring_buf);
    uint32_t entries = r->counter_groups ? r->counter_groups->entries * 2
                       : unit > 32768    ? 32768
                                         : (uint32_t)unit;
    if (entries < 2)
        entries = 2;
    if (entries > 32768)
        entries = 32768;
    while (entries <= burst && entries < 32768)
        entries *= 2;
    size_t descriptors = entries * sizeof(struct io_uring_buf);
    size_t mapping =
        (descriptors + entries * sizeof(uint64_t) + (size_t)page - 1) & ~((size_t)page - 1);
    struct gb_counter_group *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    void *m = mmap(nullptr, mapping, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        int saved = errno;
        free(g);
        /* Success always publishes a group, including in builds that
         * interpose the mapping function to inject allocation failures. */
        return saved ? -saved : -ENOMEM;
    }
    g->ring = m;
    g->values = (void *)((uint8_t *)m + descriptors);
    g->mapping = mapping;
    g->id = (uint16_t)r->counter_ids;
    g->entries = entries;
    struct io_uring_buf_reg reg = {
        .ring_addr = (uintptr_t)m, .ring_entries = entries, .bgid = g->id};
    int e = gb_sys_ring_register(r->ring.fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    if (e < 0) {
        (void)munmap(m, mapping);
        free(g);
        return e;
    }
    for (uint32_t i = 0; i < entries; ++i)
        counter_buffer(g, (uint16_t)i, true);
    __atomic_store_n(&g->ring->tail, g->tail, __ATOMIC_RELEASE);
    g->next = r->counter_groups;
    r->counter_groups = g;
    ++r->counter_ids;
    r->counter_bytes += mapping + sizeof(*g);
    *out = g;
    return 0;
}
static void counter_terminal(struct gb_reactor *r, uint32_t idx)
{
    union gb_payload *p = payload_at(r, idx);
    struct gb_counter_group *g = p->io.buffer;
    g->reserved -= p->io.length;
}
static int counter_complete(struct gb_reactor *r, uint32_t idx, struct gb_cqe *e,
                            struct gb_counter_group **writing)
{
    struct gb_counter_group *g = payload_at(r, idx)->io.buffer;
    if (e->flags & IORING_CQE_F_BUFFER) {
        unsigned id = e->flags >> IORING_CQE_BUFFER_SHIFT;
        if (id >= g->entries || (e->flags & IORING_CQE_F_BUF_MORE))
            return -EPROTO;
        if (e->result > 0) {
            if (e->result != sizeof(uint64_t))
                return -EPROTO;
            uint64_t value = g->values[id];
            e->result = !value ? -EPROTO : value > INT32_MAX ? -EOVERFLOW : (int32_t)value;
        }
        if (*writing && *writing != g)
            __atomic_store_n(&(*writing)->ring->tail, (*writing)->tail, __ATOMIC_RELEASE);
        counter_buffer(g, (uint16_t)id, false);
        *writing = g;
        e->flags &= (UINT32_C(1) << IORING_CQE_BUFFER_SHIFT) - 1;
        e->flags &= ~(uint32_t)IORING_CQE_F_BUFFER;
    } else if (e->result > 0)
        return -EPROTO;
    if (!(e->flags & IORING_CQE_F_MORE))
        counter_terminal(r, idx);
    return 0;
}
static int counter_destroy(struct gb_reactor *r)
{
    while (r->counter_groups) {
        struct gb_counter_group *g = r->counter_groups;
        if (g->reserved)
            return -EBUSY;
        struct io_uring_buf_reg reg = {.bgid = g->id};
        int e = gb_sys_ring_register(r->ring.fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
        if (e < 0)
            return e;
        r->counter_groups = g->next;
        r->counter_bytes -= g->mapping + sizeof(*g);
        (void)munmap(g->ring, g->mapping);
        free(g);
    }
    return 0;
}
