#ifndef GAYBAR_GPU_NODES_H
#define GAYBAR_GPU_NODES_H
#include "protocol/value.h"
#include "worker/wire.h"
#include <errno.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/types.h>
static inline int gb_gpu_nodes_size(const struct gb_bytes nodes[2], uint32_t prefix,
                                    uint32_t *bytes)
{
    return ckd_add(bytes, prefix, 8) || ckd_add(bytes, *bytes, nodes[0].length) ||
                   ckd_add(bytes, *bytes, nodes[1].length)
               ? -EOVERFLOW
               : 0;
}
static inline void gb_gpu_nodes_write(uint8_t *p, const struct gb_bytes nodes[2])
{
    gb_put_u32(p, nodes[0].length);
    gb_put_u32(p + 4, nodes[1].length);
    if (nodes[0].length)
        memcpy(p + 8, nodes[0].data, nodes[0].length);
    if (nodes[1].length)
        memcpy(p + 8 + nodes[0].length, nodes[1].data, nodes[1].length);
}
/* Resolve user-selected node paths on the native graphics owner. */
int gb_gpu_node_ids(const uint8_t *p, uint32_t bytes, dev_t nodes[2]);
#endif
