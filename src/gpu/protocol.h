#ifndef GAYBAR_GPU_PROTOCOL_H
#define GAYBAR_GPU_PROTOCOL_H
#include "worker/wire.h"
enum : uint32_t {
    GB_GPU_RECORDS = 0x31424647, /* GFB1 */
    GB_GPU_CHOOSE = 0x32434747,
    GB_GPU_NEXT = 0x314e4747,
    GB_GPU_FINISH = 0x31444747,
    GB_GPU_ACQUIRE = 0x31414747,
    GB_GPU_RELEASE = 0x31524747,
    GB_GPU_RELEASE_EVENT = 0x31574747,
    GB_GPU_UPLOAD = 0x31554647,
    GB_GPU_ALLOCATE = 0x334c4647, /* GFL3, color/alpha at 4, preferred allocation bytes at 40. */
    GB_GPU_REJECT = 0x314a4647,
    GB_GPU_ACQUIRE_FD = 0x31414647,
    GB_GPU_RELEASE_FD = 0x31524647,
    GB_GPU_EVENT_FD = 0x31454647,
    GB_GPU_DROP_SLOT = 0x31534647,
    GB_GPU_DROP_VIEW = 0x31564647,
    GB_GPU_LOST_RELEASE_FD = 0x314c5247, /* GRL1, exact slot, device, epoch and committed point. */
    GB_GPU_VERIFY_POINT = 0x31505647,    /* GVP1, same target with a held compositor credit. */
    GB_GPU_FIRST = 1,
    GB_GPU_LAST = 2,
    GB_GPU_TABLE = 4,
    GB_GPU_DEVICE_EVENT = 1,
    GB_GPU_FLAGS_EVENT,
    GB_GPU_INDICES_EVENT,
    GB_GPU_TRANCHE_EVENT,
    GB_GPU_PACKET_HEADER = 12,
    GB_GPU_REPLY_BYTES = 448,
    GB_GPU_CANDIDATE = 1
};
/* Native reply is one length-prefixed worker record. status precedes the
 * command and result kind. Only successful candidate and timeline/event
 * exports transfer one FD. Device identities on the wire are original Linux
 * dev_t values. The fixed plane array matches Vulkan's four MEMORY_PLANE bits. */
#endif
