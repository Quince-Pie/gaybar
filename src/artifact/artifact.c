#include "internal.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t magic[8] = {'G', 'B', 'A', 'O', 'T', 0, 2, 0};
static constexpr int required_seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;

int gb_artifact_hash(const struct gb_artifact_span *spans, size_t count,
                     uint8_t out[GB_ARTIFACT_HASH])
{
    if (!out || (count && !spans))
        return -EINVAL;
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context)
        return -ENOMEM;
    int result = -EIO;
    if (EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1)
        goto done;
    for (size_t i = 0; i < count; ++i) {
        if (spans[i].length && !spans[i].bytes) {
            result = -EINVAL;
            goto done;
        }
        if (spans[i].length && EVP_DigestUpdate(context, spans[i].bytes, spans[i].length) != 1)
            goto done;
    }
    unsigned length;
    if (EVP_DigestFinal_ex(context, out, &length) == 1 && length == GB_ARTIFACT_HASH)
        result = 0;
done:
    EVP_MD_CTX_free(context);
    return result;
}

static int key_hash(struct gb_artifact_identity *identity, const void *policy, uint32_t length)
{
    uint8_t profile[4];
    gb_put_u32(profile, GB_ARTIFACT_PROFILE);
    struct gb_artifact_span spans[] = {{magic, sizeof(magic)},
                                       {profile, sizeof(profile)},
                                       {identity->runtime, sizeof(identity->runtime)},
                                       {identity->source, sizeof(identity->source)},
                                       {policy, length}};
    return gb_artifact_hash(spans, sizeof(spans) / sizeof(spans[0]), identity->key);
}

int gb_artifact_identity(const char *runtime_id, const void *source, uint32_t source_length,
                         const void *policy, uint32_t policy_length,
                         struct gb_artifact_identity *identity)
{
    if (!runtime_id || !identity || !source || !source_length || (policy_length && !policy))
        return -EINVAL;
    struct gb_artifact_span span = {runtime_id, strlen(runtime_id)};
    int result = gb_artifact_hash(&span, 1, identity->runtime);
    if (!result) {
        span = (struct gb_artifact_span){source, source_length};
        result = gb_artifact_hash(&span, 1, identity->source);
    }
    return result < 0 ? result : key_hash(identity, policy, policy_length);
}

void gb_artifact_name(const uint8_t key[GB_ARTIFACT_HASH], char name[69])
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < GB_ARTIFACT_HASH; ++i) {
        name[i * 2] = digits[key[i] >> 4];
        name[i * 2 + 1] = digits[key[i] & 15];
    }
    memcpy(name + 64, ".gba", 5);
}

static int write_all(int fd, const void *bytes, size_t length, off_t offset)
{
    const uint8_t *position = bytes;
    while (length) {
        size_t chunk = length > 65536 ? 65536 : length;
        ssize_t n = pwrite(fd, position, chunk, offset);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return -EIO;
        position += n;
        length -= (size_t)n;
        offset += n;
    }
    return 0;
}

int gb_artifact_seal(int fd)
{
    return fcntl(fd, F_ADD_SEALS, required_seals) < 0 ? -errno : 0;
}

int gb_artifact_write(int destination, const struct gb_artifact_identity *identity,
                      const struct gb_wasm_requirements *requirements, const void *policy,
                      uint32_t policy_length, const void *code, uint32_t code_length)
{
    if (!identity || !requirements || (policy_length && !policy) || !code || code_length < 8 ||
        requirements->initial_pages > requirements->maximum_pages ||
        requirements->maximum_pages > GB_WASM_MAX_PAGES ||
        (requirements->capabilities & ~GB_WASM_CAP_ALL))
        return -EINVAL;
    struct stat info;
    if (fstat(destination, &info) < 0)
        return -errno;
    if (info.st_size || !S_ISREG(info.st_mode))
        return -EINVAL;
    int seals = fcntl(destination, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    if (seals & required_seals)
        return -EPERM;
    struct gb_artifact_identity checked = *identity;
    uint32_t cpu_count;
    int result = gb_artifact_cpu_domain(policy, policy_length, &cpu_count);
    if (result < 0)
        return result;
    result = key_hash(&checked, policy, policy_length);
    if (result < 0)
        return result;
    if (memcmp(checked.key, identity->key, sizeof(checked.key)))
        return -EINVAL;
    uint8_t header[GB_ARTIFACT_HEADER] = {};
    memcpy(header, magic, sizeof(magic));
    gb_put_u32(header + 8, policy_length);
    gb_put_u32(header + 12, code_length);
    gb_put_u32(header + 16, requirements->initial_pages);
    gb_put_u32(header + 20, requirements->maximum_pages);
    gb_put_u32(header + 24, requirements->capabilities);
    gb_put_u32(header + 28, GB_ARTIFACT_PROFILE);
    memcpy(header + 32, identity->runtime, 32);
    memcpy(header + 64, identity->source, 32);
    memcpy(header + 96, identity->key, 32);
    struct gb_artifact_span spans[] = {{header, 128}, {policy, policy_length}, {code, code_length}};
    result = gb_artifact_hash(spans, 3, header + 128);
    if (result < 0)
        return result;
    result = write_all(destination, header, sizeof(header), 0);
    if (!result)
        result = write_all(destination, policy, policy_length, sizeof(header));
    if (!result)
        result = write_all(destination, code, code_length, (off_t)sizeof(header) + policy_length);
    return result < 0 ? result : gb_artifact_seal(destination);
}

int gb_artifact_verify(const void *bytes, size_t length,
                       const struct gb_artifact_identity *expected, struct gb_artifact_view *view)
{
    if (!view)
        return -EINVAL;
    *view = (struct gb_artifact_view){};
    struct gb_artifact_view prepared;
    int result = gb_artifact_parse(bytes, length, &prepared);
    if (result < 0)
        return result;
    if (expected && (memcmp(expected->runtime, prepared.identity.runtime, 32) ||
                     memcmp(expected->source, prepared.identity.source, 32) ||
                     memcmp(expected->key, prepared.identity.key, 32)))
        return -ESTALE;
    struct gb_artifact_identity recomputed = prepared.identity;
    result = key_hash(&recomputed, prepared.policy, prepared.policy_length);
    if (result < 0)
        return result;
    if (memcmp(recomputed.key, prepared.identity.key, 32))
        return -EBADMSG;
    uint8_t digest[32];
    const uint8_t *header = bytes;
    struct gb_artifact_span spans[] = {{header, 128},
                                       {prepared.policy, prepared.policy_length},
                                       {prepared.code, prepared.code_length}};
    result = gb_artifact_hash(spans, 3, digest);
    if (!result && memcmp(digest, header + 128, 32))
        result = -EBADMSG;
    if (!result)
        *view = prepared;
    return result;
}
