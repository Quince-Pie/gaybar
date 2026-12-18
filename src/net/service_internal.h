#ifndef GAYBAR_NET_SERVICE_INTERNAL_H
#define GAYBAR_NET_SERVICE_INTERNAL_H

#include "net/service.h"

struct gb_resolver {
    const void *owner;
    struct gb_worker *worker;
    struct gb_resolver_result result;
    void (*notify)(void *);
    void *notify_context;
    uint64_t sequence, stop_deadline;
    uint32_t input_limit;
    uint8_t prefix[4];
    int fatal;
    bool ready, busy, pending, closing, stopped, closed, notifying;
};

const void *gb_resolver__owner_cookie(void);

#endif
