#include "artifact/cache.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static inline int snapshot_fd(void)
{
    int fd = memfd_create("cache-state", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    assert(fd >= 0);
    return fd;
}
static inline int fixture_artifact(unsigned source, uint32_t len, unsigned char marker,
                                   struct gb_artifact_identity *id)
{
    static const uint8_t policy[] = {1, 0, 0, 0, 0, 0, 0, 0};
    struct gb_wasm_requirements limits = {1, 2, 0};
    assert(len >= 9);
    assert(gb_artifact_identity("fixture", &source, sizeof(source), policy, sizeof(policy), id) ==
           0);
    unsigned char *code = calloc(1, len);
    assert(code);
    memcpy(code, "\0aot\6\0\0\0", 8);
    code[len - 1] = marker;
    int fd = snapshot_fd();
    assert(gb_artifact_write(fd, id, &limits, policy, sizeof(policy), code, len) == 0);
    free(code);
    return fd;
}
static inline int restore_marker(int directory, const struct gb_artifact_identity *id)
{
    int dst = snapshot_fd();
    int result = gb_cache_restore(directory, id, dst);
    if (result == 1) {
        struct gb_artifact_mapping mapping;
        assert(gb_artifact_map_trusted(dst, id->runtime, &mapping) == 0);
        result = mapping.view.code[mapping.view.code_length - 1];
        gb_artifact_unmap(&mapping);
    }
    assert(close(dst) == 0);
    return result;
}
