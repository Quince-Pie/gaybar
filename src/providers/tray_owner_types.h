#ifndef GAYBAR_PROVIDERS_TRAY_OWNER_TYPES_H
#define GAYBAR_PROVIDERS_TRAY_OWNER_TYPES_H
#include "module/bus_message.h"
#include "module/bus_owners.h"
struct owner_query {
    struct gb_bytes service;
    uint64_t request, generation;
    union {
        uint64_t deadline;
        struct {
            uint32_t retry_previous, retry_next;
        };
    };
    uint64_t retry;
    uint32_t domain, hash;
    bool pending, queued_retry;
    int error;
};
struct owner_client_index {
    uint32_t hash, slot;
};
struct owner_clients {
    struct owner_query *records;
    struct owner_client_index *index;
    size_t budget, allocation, peak;
    uint32_t capacity, count, free_head, retry_head, retry_tail;
};
enum : uint32_t { OWNER_SERVICE, OWNER_HOST, OWNER_WATCHER };
struct owner_rpc {
    struct gb_bus_message message;
    struct gb_owner_query query;
    uint64_t generation, deadline;
    uint32_t serial;
};
#endif
