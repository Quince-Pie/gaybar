#ifndef GAYBAR_REACTOR_INTERNAL_H
#define GAYBAR_REACTOR_INTERNAL_H

#include "deadline.h"
#include "reactor.h"

enum gb_slot_phase : uint8_t {
    GB_SLOT_FREE,
    GB_SLOT_QUEUED,
    GB_SLOT_KERNEL,
    GB_SLOT_TERMINAL,
    GB_SLOT_TIMER,
    GB_SLOT_RETIRED
};
enum gb_source_phase : uint8_t {
    GB_SOURCE_FREE,
    GB_SOURCE_OPEN,
    GB_SOURCE_CLOSING,
    GB_SOURCE_RETIRED
};
enum : uint16_t { GB_SLOT_CANCELLED = 1, GB_SLOT_DELIVERED = 2, GB_SLOT_DESCRIPTOR = 4 };

union gb_payload {
    struct {
        uint64_t offset, length;
    } range;
    struct {
        void *buffer;
        uint64_t offset;
        uint32_t length;
        uint32_t flags;
    } io;
    struct {
        const char *name;
        const void *data;
        uint32_t length, flags;
    } path;
    uint64_t cancel_target;
    uint32_t timer_position;
    struct {
        int32_t result;
        uint32_t flags;
    } ready;
};
static_assert(sizeof(union gb_payload) == 24);

struct gb_slot {
    uint64_t owner;
    void *context;
    uint32_t generation;
    uint32_t source;
    uint32_t next;
    enum gb_slot_phase phase;
    enum gb_io_kind kind;
    uint16_t flags;
};
static_assert(sizeof(struct gb_slot) == 32);

struct gb_source_slot {
    uint64_t owner;
    uint64_t references;
    int fd;
    uint32_t generation;
    uint32_t next;
    enum gb_source_phase phase;
};
static_assert(sizeof(struct gb_source_slot) == 32);

struct gb_reactor {
    struct gb_ring ring;
    const void *owner_thread;
    struct gb_slot *slots;
    union gb_payload *payloads;
    struct gb_source_slot *sources;
    size_t operation_bytes;
    size_t metadata_map_bytes, payload_map_bytes;
    size_t source_bytes;
    uint64_t operation_count, source_count;
    uint64_t pending_count, operations_high_water, sources_high_water, pending_high_water;
    uint32_t operation_capacity, source_capacity;
    uint32_t unused_slot;
    uint32_t unused_source;
    uint32_t free_slot, free_source;
    uint32_t pending_head, pending_tail;
    uint32_t ready_head, ready_tail;
    struct gb_deadline_entry *deadline_entries;
    size_t deadline_bytes;
    uint32_t deadline_count, deadline_capacity;
    struct gb_counter_group *counter_groups;
    size_t counter_bytes;
    uint32_t counter_ids;
    int broken;
    bool stopping;
    bool kernel_first;
};

static inline struct gb_slot *gb_slot_at(struct gb_reactor *reactor, uint32_t index)
{
    return &reactor->slots[index];
}

static inline union gb_payload *payload_at(const struct gb_reactor *reactor, uint32_t index)
{
    return &reactor->payloads[index];
}

#endif
