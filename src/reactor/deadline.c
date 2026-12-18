#include "reactor_internal.h"

#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static constexpr uint32_t deadline_nil = UINT32_MAX;
/* Each 4-child group begins at a 4-entry boundary. Four 16-byte children fit
 * one cacheline without increasing the size of every record. */
static constexpr uint32_t deadline_padding = GB_DEADLINE_ARITY - 1;

void gb_deadline_init(struct gb_reactor *reactor)
{
    (void)reactor;
}

static struct gb_deadline_entry *deadline_entry(const struct gb_reactor *reactor, uint32_t position)
{
    return &reactor->deadline_entries[(size_t)position + deadline_padding];
}

int gb_deadline_reserve(struct gb_reactor *reactor)
{
    if (reactor->deadline_count < reactor->deadline_capacity)
        return 0;
    if (reactor->deadline_capacity == UINT32_MAX)
        return -EOVERFLOW;
    uint32_t capacity = !reactor->deadline_capacity ? 64
                        : reactor->deadline_capacity > UINT32_MAX / 2
                            ? UINT32_MAX
                            : reactor->deadline_capacity * 2;
    size_t count, bytes;
    if (ckd_add(&count, capacity, deadline_padding) ||
        ckd_mul(&bytes, count, sizeof(struct gb_deadline_entry)))
        return -EOVERFLOW;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)))
        return -EINVAL;
    if (ckd_add(&bytes, bytes, (size_t)page - 1))
        return -EOVERFLOW;
    bytes &= ~((size_t)page - 1);
    void *entries = reactor->deadline_entries;
    if (!entries)
        entries = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    else if (bytes != reactor->deadline_bytes)
        entries = mremap(entries, reactor->deadline_bytes, bytes, MREMAP_MAYMOVE);
    if (entries == MAP_FAILED)
        return -errno;
    reactor->deadline_entries = entries;
    reactor->deadline_bytes = bytes;
    reactor->deadline_capacity = capacity;
    return 0;
}

static void heap_put(struct gb_reactor *reactor, uint32_t position, struct gb_deadline_entry entry)
{
    *deadline_entry(reactor, position) = entry;
    payload_at(reactor, entry.slot)->timer_position = position;
}

static void sift_up(struct gb_reactor *reactor, uint32_t position, struct gb_deadline_entry entry)
{
    while (position) {
        uint32_t parent = (position - 1) / GB_DEADLINE_ARITY;
        struct gb_deadline_entry above = *deadline_entry(reactor, parent);
        if (above.when <= entry.when)
            break;
        heap_put(reactor, position, above);
        position = parent;
    }
    heap_put(reactor, position, entry);
}

static void sift_down(struct gb_reactor *reactor, uint32_t position, struct gb_deadline_entry entry)
{
    for (;;) {
        uint64_t first = (uint64_t)position * GB_DEADLINE_ARITY + 1;
        if (first >= reactor->deadline_count)
            break;
        uint32_t best = (uint32_t)first;
        uint64_t best_when = deadline_entry(reactor, best)->when;
        uint64_t end = first + GB_DEADLINE_ARITY;
        if (end > reactor->deadline_count)
            end = reactor->deadline_count;
        for (uint64_t child = first + 1; child < end; ++child) {
            uint64_t candidate = deadline_entry(reactor, (uint32_t)child)->when;
            if (candidate < best_when) {
                best = (uint32_t)child;
                best_when = candidate;
            }
        }
        if (entry.when <= best_when)
            break;
        heap_put(reactor, position, *deadline_entry(reactor, best));
        position = best;
    }
    heap_put(reactor, position, entry);
}

void gb_deadline_insert(struct gb_reactor *reactor, uint32_t slot, uint64_t when)
{
    uint32_t position = reactor->deadline_count++;
    sift_up(reactor, position, (struct gb_deadline_entry){.slot = slot, .when = when});
}

void gb_deadline_remove(struct gb_reactor *reactor, uint32_t slot)
{
    uint32_t position = payload_at(reactor, slot)->timer_position;
    if (position >= reactor->deadline_count || deadline_entry(reactor, position)->slot != slot)
        abort();
    struct gb_deadline_entry last = *deadline_entry(reactor, --reactor->deadline_count);
    if (position < reactor->deadline_count) {
        if (position &&
            last.when < deadline_entry(reactor, (position - 1) / GB_DEADLINE_ARITY)->when)
            sift_up(reactor, position, last);
        else
            sift_down(reactor, position, last);
    }
    payload_at(reactor, slot)->timer_position = deadline_nil;
}

void gb_deadline_update(struct gb_reactor *reactor, uint32_t slot, uint64_t when)
{
    uint32_t position = payload_at(reactor, slot)->timer_position;
    struct gb_deadline_entry entry = *deadline_entry(reactor, position);
    uint64_t previous = entry.when;
    entry.when = when;
    if (when < previous)
        sift_up(reactor, position, entry);
    else if (when > previous)
        sift_down(reactor, position, entry);
}

uint32_t gb_deadline_first(const struct gb_reactor *reactor, uint64_t *when)
{
    if (!reactor->deadline_count)
        return deadline_nil;
    const struct gb_deadline_entry *entry = deadline_entry(reactor, 0);
    *when = entry->when;
    return entry->slot;
}

void gb_deadline_destroy(struct gb_reactor *reactor)
{
    if (reactor->deadline_entries)
        (void)munmap(reactor->deadline_entries, reactor->deadline_bytes);
    reactor->deadline_entries = nullptr;
    reactor->deadline_bytes = 0;
    reactor->deadline_capacity = reactor->deadline_count = 0;
}
