#include "internal.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

int gb_artifact_cpu_domain(const uint8_t *policy, uint32_t length, uint32_t *count)
{
    if (!policy || length < 8 || !count)
        return -EBADMSG;
    uint32_t n = gb_get_u32(policy);
    if (!n || n > (length - 4) / 4)
        return -EBADMSG;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t cpu = gb_get_u32(policy + 4 + (size_t)i * 4);
        if (cpu > INT_MAX || (i && cpu <= previous))
            return -EBADMSG;
        previous = cpu;
    }
    *count = n;
    return 0;
}

int gb_artifact_parse(const uint8_t *bytes, size_t length, struct gb_artifact_view *view)
{
    static const uint8_t magic[] = {'G', 'B', 'A', 'O', 'T', 0, 2, 0};
    if (!bytes || !view || length < GB_ARTIFACT_HEADER || memcmp(bytes, magic, sizeof(magic)) ||
        gb_get_u32(bytes + 28) != GB_ARTIFACT_PROFILE)
        return -ENOEXEC;
    uint32_t policy_length = gb_get_u32(bytes + 8), code_length = gb_get_u32(bytes + 12);
    size_t expected = GB_ARTIFACT_HEADER;
    if (ckd_add(&expected, expected, policy_length) || ckd_add(&expected, expected, code_length) ||
        expected != length || code_length < 8)
        return -EBADMSG;
    *view = (struct gb_artifact_view){
        .requirements = {gb_get_u32(bytes + 16), gb_get_u32(bytes + 20), gb_get_u32(bytes + 24)},
        .policy = bytes + GB_ARTIFACT_HEADER,
        .policy_length = policy_length,
        .code = bytes + GB_ARTIFACT_HEADER + policy_length,
        .code_length = code_length};
    if (view->requirements.initial_pages > view->requirements.maximum_pages ||
        view->requirements.maximum_pages > GB_WASM_MAX_PAGES ||
        (view->requirements.capabilities & ~GB_WASM_CAP_ALL))
        return -EBADMSG;
    int result = gb_artifact_cpu_domain(view->policy, view->policy_length, &view->cpu_count);
    if (result < 0)
        return result;
    view->cpus = view->policy + 4;
    static const uint8_t aot_magic[] = {0, 'a', 'o', 't'};
    if (memcmp(view->code, aot_magic, sizeof(aot_magic)))
        return -ENOEXEC;
    memcpy(view->identity.runtime, bytes + 32, 32);
    memcpy(view->identity.source, bytes + 64, 32);
    memcpy(view->identity.key, bytes + 96, 32);
    return 0;
}

int gb_artifact_map_trusted(int fd, const uint8_t runtime[GB_ARTIFACT_HASH],
                            struct gb_artifact_mapping *mapping)
{
    if (!mapping || !runtime)
        return -EINVAL;
    *mapping = (struct gb_artifact_mapping){};
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return -EPERM;
    struct stat info;
    if (fstat(fd, &info) < 0)
        return -errno;
    if (!S_ISREG(info.st_mode) || info.st_size < GB_ARTIFACT_HEADER ||
        (uint64_t)info.st_size > (uint64_t)GB_ARTIFACT_HEADER + UINT32_MAX + UINT32_MAX)
        return -ENOEXEC;
    size_t length = (size_t)info.st_size;
    void *address = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, fd, 0);
    if (address == MAP_FAILED)
        return -errno;
    struct gb_artifact_view view;
    int result = gb_artifact_parse(address, length, &view);
    if (!result && memcmp(runtime, view.identity.runtime, GB_ARTIFACT_HASH))
        result = -ESTALE;
    if (result < 0) {
        (void)munmap(address, length);
        return result;
    }
    *mapping = (struct gb_artifact_mapping){.address = address, .length = length, .view = view};
    return 0;
}

void gb_artifact_unmap(struct gb_artifact_mapping *mapping)
{
    if (mapping && mapping->address) {
        (void)munmap(mapping->address, mapping->length);
        *mapping = (struct gb_artifact_mapping){};
    }
}
