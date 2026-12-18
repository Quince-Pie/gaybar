#include "api.h"
#include <stdatomic.h>
#include <string.h>
static_assert(ATOMIC_LLONG_LOCK_FREE == 2);
static_assert(sizeof(_Atomic uint64_t) == sizeof(uint64_t));
void gb_render_publish(void *control, uint64_t sequence)
{
    atomic_store_explicit((_Atomic uint64_t *)control, sequence, memory_order_release);
}
uint64_t gb_render_observe(const void *control)
{
    return atomic_load_explicit((const _Atomic uint64_t *)control, memory_order_acquire);
}

void gb_render_publish_scene(void *control, uint64_t sequence, uint64_t scene)
{
    memcpy((uint8_t *)control + 8, &scene, 8);
    gb_render_publish(control, sequence);
}
uint64_t gb_render_observe_scene(const void *control, uint64_t scene)
{
    uint64_t seq = gb_render_observe(control), stored = 0;
    if (seq)
        memcpy(&stored, (const uint8_t *)control + 8, 8);
    return stored == scene ? seq : 0;
}
