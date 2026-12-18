static constexpr uint32_t OWNER_CLIENT_NONE = UINT32_MAX;
static uint32_t owner_client_hash(uint32_t domain, uint64_t id)
{
    uint64_t h = id ^ ((uint64_t)domain * UINT64_C(0x9e3779b97f4a7c15));
    h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(h ^ (h >> 31) ^ (h >> 32));
}
static size_t owner_clients_bytes(uint32_t capacity)
{
    return (size_t)capacity * (sizeof(struct owner_query) + 2 * sizeof(struct owner_client_index));
}
static struct owner_query *owner_consumer(uint32_t domain, uint64_t id)
{
    struct owner_clients *m = &client.owners;
    if (!m->count)
        return nullptr;
    uint32_t hash = owner_client_hash(domain, id), mask = m->capacity * 2 - 1, at = hash & mask;
    while (m->index[at].slot != OWNER_CLIENT_NONE) {
        struct owner_query *q = &m->records[m->index[at].slot];
        if (m->index[at].hash == hash && q->domain == domain && q->request == id)
            return q;
        at = (at + 1) & mask;
    }
    return nullptr;
}
static void owner_client_insert(uint32_t slot)
{
    struct owner_clients *m = &client.owners;
    uint32_t hash = m->records[slot].hash, mask = m->capacity * 2 - 1, at = hash & mask;
    while (m->index[at].slot != OWNER_CLIENT_NONE)
        at = (at + 1) & mask;
    m->index[at] = (struct owner_client_index){hash, slot};
}
static int owner_clients_grow(void)
{
    struct owner_clients *m = &client.owners;
    if (m->capacity >= UINT32_MAX / 4)
        return -GB_EOVERFLOW;
    uint32_t capacity = m->capacity ? m->capacity * 2 : 1;
    size_t bytes;
    if (ckd_mul(&bytes, capacity, owner_clients_bytes(1)))
        return -GB_EOVERFLOW;
    if (bytes > m->budget - m->allocation)
        return -GB_ENOSPC;
    struct owner_query *q = malloc(bytes);
    if (!q)
        return -GB_ENOMEM;
    if (m->capacity)
        memcpy(q, m->records, m->capacity * sizeof(*q));
    struct owner_client_index *index = (void *)(q + capacity);
    memset(index, 255, capacity * 2 * sizeof(*index));
    for (uint32_t i = m->capacity; i < capacity; ++i)
        q[i] = (struct owner_query){.domain = i + 1 == capacity ? m->free_head : i + 1};
    if (m->allocation + bytes > m->peak)
        m->peak = m->allocation + bytes;
    free(m->records);
    m->allocation = m->allocation - owner_clients_bytes(m->capacity) + bytes;
    m->records = q;
    m->index = index;
    m->free_head = m->capacity;
    m->capacity = capacity;
    for (uint32_t i = 0; i < capacity; ++i)
        if (q[i].request)
            owner_client_insert(i);
    return 0;
}
static int owner_client_get(uint32_t domain, uint64_t id, struct owner_query **out)
{
    if (!id)
        return -GB_EINVAL;
    *out = owner_consumer(domain, id);
    if (*out)
        return 0;
    struct owner_clients *m = &client.owners;
    int r = m->free_head == OWNER_CLIENT_NONE ? owner_clients_grow() : 0;
    if (r)
        return r;
    uint32_t slot = m->free_head;
    m->free_head = m->records[slot].domain;
    m->records[slot] = (struct owner_query){
        .request = id, .domain = domain, .hash = owner_client_hash(domain, id)};
    owner_client_insert(slot);
    ++m->count;
    *out = &m->records[slot];
    return 1;
}
static void owner_client_retry_remove(struct owner_query *q)
{
    if (!q->queued_retry)
        return;
    struct owner_clients *m = &client.owners;
    if (q->retry_previous != OWNER_CLIENT_NONE)
        m->records[q->retry_previous].retry_next = q->retry_next;
    else
        m->retry_head = q->retry_next;
    if (q->retry_next != OWNER_CLIENT_NONE)
        m->records[q->retry_next].retry_previous = q->retry_previous;
    else
        m->retry_tail = q->retry_previous;
    q->queued_retry = false;
}
static void owner_client_retry_add(struct owner_query *q)
{
    struct owner_clients *m = &client.owners;
    owner_client_retry_remove(q);
    uint32_t slot = (uint32_t)(q - m->records);
    /* One immutable retry delay, sampled from a monotonic clock at insertion,
     * gives this queue deadline order without another heap. */
    q->retry = tray_after(gb_module_monotonic(), client.options.retry);
    q->retry_previous = m->retry_tail;
    q->retry_next = OWNER_CLIENT_NONE;
    if (m->retry_tail != OWNER_CLIENT_NONE)
        m->records[m->retry_tail].retry_next = slot;
    else
        m->retry_head = slot;
    m->retry_tail = slot;
    q->queued_retry = true;
    q->pending = false;
}
static void owner_client_remove(uint32_t domain, uint64_t id)
{
    struct owner_query *q = owner_consumer(domain, id);
    if (!q)
        return;
    struct owner_clients *m = &client.owners;
    owner_client_retry_remove(q);
    uint32_t slot = (uint32_t)(q - m->records), mask = m->capacity * 2 - 1, hole = q->hash & mask;
    while (m->index[hole].slot != slot)
        hole = (hole + 1) & mask;
    for (uint32_t at = (hole + 1) & mask; m->index[at].slot != OWNER_CLIENT_NONE;
         at = (at + 1) & mask) {
        uint32_t start = m->index[at].hash & mask;
        if (((hole - start) & mask) < ((at - start) & mask)) {
            m->index[hole] = m->index[at];
            hole = at;
        }
    }
    m->index[hole].slot = OWNER_CLIENT_NONE;
    *q = (struct owner_query){.domain = m->free_head};
    m->free_head = slot;
    --m->count;
}
static int owner_clients_init(size_t budget)
{
    if (budget < sizeof(client.owners))
        return -GB_EINVAL;
    client.owners = (struct owner_clients){.budget = budget,
                                           .allocation = sizeof(client.owners),
                                           .peak = sizeof(client.owners),
                                           .free_head = OWNER_CLIENT_NONE,
                                           .retry_head = OWNER_CLIENT_NONE,
                                           .retry_tail = OWNER_CLIENT_NONE};
    return 0;
}
static void owner_clients_clear(void)
{
    struct owner_clients *m = &client.owners;
    free(m->records);
    size_t budget = m->budget, peak = m->peak;
    *m = (struct owner_clients){.budget = budget,
                                .allocation = sizeof(*m),
                                .peak = peak,
                                .free_head = OWNER_CLIENT_NONE,
                                .retry_head = OWNER_CLIENT_NONE,
                                .retry_tail = OWNER_CLIENT_NONE};
}
