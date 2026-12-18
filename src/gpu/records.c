#include "records.h"
#include "protocol.h"
#include <errno.h>
int gb_gpu_records(struct gb_gpu_feedback *b, const uint8_t *p, uint32_t len, int *fd)
{
    if (!p || !b || !fd || len < GB_GPU_PACKET_HEADER || gb_get_u32(p) != GB_GPU_RECORDS)
        return -EPROTO;
    uint32_t flags = gb_get_u32(p + 4), size = gb_get_u32(p + 8);
    if (flags & ~(uint32_t)(GB_GPU_FIRST | GB_GPU_LAST | GB_GPU_TABLE) ||
        ((*fd >= 0) != !!(flags & GB_GPU_TABLE)) || (!(flags & GB_GPU_TABLE) && size))
        return -EPROTO;
    int r = 0;
    if (flags & GB_GPU_TABLE) {
        int table = *fd;
        *fd = -1;
        r = gb_gpu_feedback_table(b, table, size);
    }
    for (uint32_t at = GB_GPU_PACKET_HEADER; !r && at < len;) {
        if (len - at < 8)
            return -EPROTO;
        uint32_t kind = gb_get_u32(p + at), n = gb_get_u32(p + at + 4);
        at += 8;
        if (n > len - at)
            return -EPROTO;
        if (kind == GB_GPU_DEVICE_EVENT)
            r = gb_gpu_feedback_device(b, p + at, n);
        else if (kind == GB_GPU_FLAGS_EVENT && n == 4)
            r = gb_gpu_feedback_flags(b, gb_get_u32(p + at));
        else if (kind == GB_GPU_INDICES_EVENT)
            r = gb_gpu_feedback_indices(b, p + at, n);
        else if (kind == GB_GPU_TRANCHE_EVENT && !n)
            r = gb_gpu_feedback_tranche(b);
        else
            return -EPROTO;
        at += n;
    }
    return r;
}
