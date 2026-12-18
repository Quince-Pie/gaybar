#ifndef GAYBAR_SYSTEM_EPOCH_H
#define GAYBAR_SYSTEM_EPOCH_H
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>

/* Shared native identity namespace. Initialize before publication, never reset
 * while identities can remain observable. Zero denotes exhausted storage.
 * Reservation does not publish any associated object or memory. */
struct gb_epoch_allocator {
    _Atomic uint64_t next;
};
static inline void gb_epoch_init(struct gb_epoch_allocator *allocator, uint64_t first)
{
    atomic_init(&allocator->next, first);
}
[[nodiscard]] static inline int gb_epoch_reserve(struct gb_epoch_allocator *allocator,
                                                 uint64_t count, uint64_t *first)
{
    if (!allocator || !first || !count)
        return -EINVAL;
    uint64_t old = atomic_load_explicit(&allocator->next, memory_order_relaxed);
    for (;;) {
        if (!old || count - 1 > UINT64_MAX - old)
            return -EOVERFLOW;
        uint64_t last = old + count - 1, next = last == UINT64_MAX ? 0 : last + 1;
        if (atomic_compare_exchange_weak_explicit(&allocator->next, &old, next,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            *first = old;
            return 0;
        }
    }
}
#endif
