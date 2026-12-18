#ifndef GAYBAR_WORKSPACE_NVME_STATE_H
#define GAYBAR_WORKSPACE_NVME_STATE_H
#include "nvme_work.h"
struct workspace_prp {
    uint64_t address, next;
    uint32_t left, page_left;
    bool direct;
};
struct workspace_segment {
    uint64_t address;
    uint32_t length;
};
struct workspace_nvme {
    struct workspace_prp prp;
    uint64_t capacity, ticket, offset;
    uint32_t ready, irq_queues, sqhd_sqid, cq, bytes;
    uint16_t cid, barrier_cid, barrier_sqhd;
    uint8_t last_queue, command, segments;
    bool waiting, fua, queued_barrier, disable_cache, shutdown_barrier, shutdown_done, fatal;
    struct workspace_segment span[1 + WORKSPACE_IO_QUANTUM / 4096];
};
#endif
