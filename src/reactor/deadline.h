#ifndef GAYBAR_REACTOR_DEADLINE_H
#define GAYBAR_REACTOR_DEADLINE_H

#include <stdint.h>

enum : uint32_t { GB_DEADLINE_ARITY = 4 };

struct gb_reactor;
struct gb_deadline_entry {
    uint64_t when;
    uint32_t slot;
};
static_assert(sizeof(struct gb_deadline_entry) == 16);

void gb_deadline_init(struct gb_reactor *reactor);
int gb_deadline_reserve(struct gb_reactor *reactor);
void gb_deadline_insert(struct gb_reactor *reactor, uint32_t slot, uint64_t when);
void gb_deadline_remove(struct gb_reactor *reactor, uint32_t slot);
void gb_deadline_update(struct gb_reactor *reactor, uint32_t slot, uint64_t when);
uint32_t gb_deadline_first(const struct gb_reactor *reactor, uint64_t *when);
void gb_deadline_destroy(struct gb_reactor *reactor);

#endif
