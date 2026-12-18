#include "nodes.h"
#include <stdlib.h>
#include <sys/stat.h>
int gb_gpu_node_ids(const uint8_t *p, uint32_t length, dev_t nodes[2])
{
    if (length < 8)
        return -EPROTO;
    uint32_t lengths[] = {gb_get_u32(p), gb_get_u32(p + 4)};
    if ((uint64_t)8 + lengths[0] + lengths[1] != length)
        return -EPROTO;
    p += 8;
    for (unsigned i = 0; i < 2; ++i) {
        nodes[i] = 0;
        uint32_t n = lengths[i];
        if (!n)
            continue;
        if (memchr(p, 0, n))
            return -EINVAL;
        char *path = strndup((const char *)p, n);
        if (!path)
            return -ENOMEM;
        struct stat st;
        int r = stat(path, &st) < 0 ? -errno : !S_ISCHR(st.st_mode) ? -ENODEV : 0;
        free(path);
        if (r)
            return r;
        nodes[i] = st.st_rdev;
        p += n;
    }
    return 0;
}
