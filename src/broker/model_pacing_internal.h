#ifndef GAYBAR_BROKER_MODEL_PACING_INTERNAL_H
#define GAYBAR_BROKER_MODEL_PACING_INTERNAL_H

#include "broker/model_pacing.h"

struct source_slot {
    struct gb_pacing_source pacing;
    struct gb_model_frame *frame;
};
static_assert(offsetof(struct source_slot, pacing) == 0);

struct gb_model_pacing {
    const void *owner;
    struct gb_pacing *registry;
    uint64_t epoch, live;
    size_t budget, allocation;
    struct source_slot *segments[32];
    struct gb_pacing_change *changes;
    struct gb_pacing_publication publication;
    uint32_t count, candidate_count, change_capacity, staged, retired, expected, closing;
    bool active, stopping;
};

#endif
