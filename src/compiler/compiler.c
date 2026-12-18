#include "compiler.h"
#include "artifact/cache.h"
#include "codegen.h"
#include "cpu.h"
#include "host_cpu.h"
#include "options.h"
#include "source/content.h"
#include "system/paths.h"
#include "worker/channel.h"
#include "worker/policy.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <gaybar_wamr_build.h>
#include <gaybar_wamrc_build.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int failure(struct gb_wasm_error *error, enum gb_wasm_stage stage, int result,
                   const char *detail)
{
    *error = (struct gb_wasm_error){.stage = stage, .error = result};
    (void)snprintf(error->detail, sizeof(error->detail), "%s",
                   detail ? detail : "compiler failure");
    return result;
}

static int encode_policy(const char *triple, const struct gb_cpu_profile *profile, uint8_t **bytes,
                         uint32_t *length)
{
    const char *strings[] = {gb_compiler_adapter_id, GB_WAMRC_BUILD_ID, triple, profile->name,
                             profile->features};
    uint32_t domain_length, total;
    if (ckd_mul(&domain_length, profile->count, 4) || ckd_add(&domain_length, domain_length, 4) ||
        ckd_add(&total, domain_length, 12))
        return -EOVERFLOW;
    for (unsigned i = 0; i < sizeof(strings) / sizeof(strings[0]); ++i) {
        size_t size = strlen(strings[i]);
        if (ckd_add(&total, total, 4) || ckd_add(&total, total, size))
            return -EOVERFLOW;
    }
    uint32_t pad = (8u - (total & 7u)) & 7u;
    if (ckd_add(&total, total, pad))
        return -EOVERFLOW;
    uint8_t *buffer = calloc(1, total);
    if (!buffer)
        return -ENOMEM;
    gb_put_u32(buffer, profile->count);
    for (uint32_t i = 0; i < profile->count; ++i)
        gb_put_u32(buffer + 4 + (size_t)i * 4, profile->cpus[i]);
    gb_put_u32(buffer + domain_length, optimization_level);
    gb_put_u32(buffer + domain_length + 4, code_model);
    gb_put_u32(buffer + domain_length + 8, compile_flags);
    uint32_t position = domain_length + 12;
    for (unsigned i = 0; i < sizeof(strings) / sizeof(strings[0]); ++i) {
        uint32_t size = (uint32_t)strlen(strings[i]);
        gb_put_u32(buffer + position, size);
        memcpy(buffer + position + 4, strings[i], size);
        position += 4 + size;
    }
    *bytes = buffer;
    *length = total;
    return 0;
}

struct emission {
    const struct gb_artifact_identity *identity;
    const uint8_t *policy;
    uint32_t policy_length;
};

static int emit_artifact(void *context, const struct gb_wasm_requirements *requirements,
                         const uint8_t *code, uint32_t length)
{
    const struct emission *emission = context;
    return gb_artifact_write(5, emission->identity, requirements, emission->policy,
                             emission->policy_length, code, length);
}

static int compile_module(uint8_t *source, uint32_t length, const struct gb_wasm_limits *limits,
                          const struct gb_artifact_identity *identity, const uint8_t *policy,
                          uint32_t policy_length, char *cpu, char *features, uint32_t *code_length,
                          struct gb_wasm_error *error)
{
    char *path;
    int result = gb_bundle_path("libgaybar-codegen.so", &path);
    if (result < 0)
        return failure(error, GB_WASM_COMPILE, result, "cannot locate compiler backend");
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    free(path);
    if (!library)
        return failure(error, GB_WASM_COMPILE, -ELIBACC, dlerror());
    const struct gb_codegen_api *api = dlsym(library, "gb_codegen_api_v1");
    if (!api || api->version != 1 || api->size != sizeof(*api) || !api->compile || !api->identity ||
        strcmp(api->identity, gb_compiler_adapter_id)) {
        (void)dlclose(library);
        return failure(error, GB_WASM_COMPILE, -ELIBBAD,
                       "compiler backend ABI or build identity differs");
    }
    struct emission emission = {identity, policy, policy_length};
    result = api->compile(source, length, limits, cpu, features, emit_artifact, &emission,
                          code_length, error);
    if (dlclose(library) && !result)
        result = failure(error, GB_WASM_COMPILE, -ELIBBAD, dlerror());
    return result;
}

static int prepare(const struct gb_wasm_limits *limits, bool receipt,
                   uint8_t record[GB_COMPILER_RECEIPT_BYTES], struct gb_wasm_error *error)
{
    int result = gb_cache_check_directory(6);
    if (result < 0)
        return failure(error, GB_WASM_ARTIFACT, result,
                       "cache directory is not private to this user");
    struct stat output_info;
    int seals = fcntl(5, F_GET_SEALS);
    if (seals < 0 || fstat(5, &output_info) < 0)
        return failure(error, GB_WASM_ARTIFACT, -errno, "compiler output is not a sealable file");
    if (output_info.st_size || (seals & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)))
        return failure(error, GB_WASM_ARTIFACT, -EINVAL,
                       "compiler output is not empty and writable");
    uint8_t *source = nullptr, *policy = nullptr;
    size_t source_length = 0;
    uint32_t policy_length = 0, code_length = 0;
    char *triple = nullptr;
    struct gb_cpu_profile profile = {};
    struct gb_content_id captured;
    int certificate = receipt ? gb_content_certificate(4, UINT32_MAX, &captured) : 0;
    if (certificate < 0) {
        result = failure(error, GB_WASM_LOAD, certificate, "cannot identify compiler input");
        goto done;
    }
    result = gb_child_source(4, &source, &source_length);
    if (result < 0) {
        result = failure(error, GB_WASM_LOAD, result, "cannot snapshot module source");
        goto done;
    }
    if (receipt && !certificate)
        gb_content_memory(source, source_length, &captured);
    else if (receipt && captured.size != source_length) {
        result = failure(error, GB_WASM_LOAD, -ESTALE, "certified module length differs");
        goto done;
    }
    triple = gb_host_target_triple();
    if (!triple) {
        result = failure(error, GB_WASM_COMPILE, -ENOMEM, "cannot resolve native compiler target");
        goto done;
    }
    result = gb_cpu_profile_create(&profile);
    if (result < 0) {
        result = failure(error, GB_WASM_COMPILE, result, "cannot certify the allowed CPU domain");
        goto done;
    }
    result = encode_policy(triple, &profile, &policy, &policy_length);
    if (result < 0) {
        result = failure(error, GB_WASM_COMPILE, result, "cannot encode compiler policy");
        goto done;
    }
    struct gb_artifact_identity identity;
    result = gb_artifact_identity(GB_WAMR_BUILD_ID, source, (uint32_t)source_length, policy,
                                  policy_length, &identity);
    if (result < 0) {
        result =
            failure(error, GB_WASM_ARTIFACT, result, "cannot identify source and compiler policy");
        goto done;
    }
    int restored = gb_cache_restore(6, &identity, 5);
    int cache_error = restored < 0 ? restored : 0;
    if (restored == 1) {
        static constexpr uint8_t runtime_identity[32] = GB_WAMR_BUILD_SHA256;
        struct gb_artifact_mapping mapping;
        result = gb_artifact_map_trusted(5, runtime_identity, &mapping);
        if (!result) {
            result = gb_wasm_check_limits(&mapping.view.requirements, limits);
            code_length = mapping.view.code_length;
            gb_artifact_unmap(&mapping);
        }
        if (result < 0) {
            result =
                failure(error, GB_WASM_ARTIFACT, result, "cached module exceeds its runtime grant");
            goto done;
        }
    } else {
        uint64_t recovered = 0;
        (void)gb_cache_recover(6, &recovered);
        if (ftruncate(5, 0) < 0) {
            result = failure(error, GB_WASM_ARTIFACT, -errno, "cannot reset failed cache snapshot");
            goto done;
        }
        result = compile_module(source, (uint32_t)source_length, limits, &identity, policy,
                                policy_length, profile.name, profile.features, &code_length, error);
        if (result < 0)
            goto done;
        /* The cache is a disposable derivative. Persistence failure is reported
         * separately; the verified sealed compilation result remains usable. */
        int published = gb_cache_publish(6, &identity, 5);
        if (published < 0)
            cache_error = published;
        else {
            int evicted =
                gb_cache_evict(6, GB_CACHE_DEFAULT_MAX_BYTES, &identity, nullptr, nullptr);
            if (evicted < 0 && !cache_error)
                cache_error = evicted;
        }
    }
    gb_put_u32(record, gb_compiler_ready_bytes(receipt) - 4);
    if (receipt)
        memcpy(record + GB_COMPILER_METADATA_BYTES, captured.bytes, sizeof(captured.bytes));
    memcpy(record + 4, identity.key, 32);
    gb_put_u32(record + 36, restored == 1);
    gb_put_u32(record + 40, (uint32_t)cache_error);
    gb_put_u32(record + 44, (uint32_t)source_length);
    gb_put_u32(record + 48, code_length);
    result = 0;
done:
    gb_cpu_profile_free(&profile);
    if (triple)
        free(triple);
    free(source);
    free(policy);
    return result;
}

int gb_compiler_child(pid_t parent)
{
    struct gb_worker_header header;
    struct gb_wasm_limits limits;
    enum gb_worker_image image;
    bool receipt = false;
    if (gb_child_hello(parent, &header, &limits, &image, &receipt) < 0 ||
        image != GB_WORKER_COMPILER)
        return 70;
    uint8_t record[GB_COMPILER_RECEIPT_BYTES];
    struct gb_wasm_error error = {};
    header.status = prepare(&limits, receipt, record, &error);
    (void)close(4);
    (void)close(5);
    (void)close(6);
    header.type = GB_WORKER_READY;
    int result = gb_child_reply(&header, record,
                                header.status ? 0 : gb_compiler_ready_bytes(receipt), &error);
    if (result < 0 || header.status)
        return 70;
    uint64_t epoch = header.epoch;
    uint8_t bytes[GB_WORKER_HEADER_BYTES];
    if (gb_child_receive(bytes, sizeof(bytes)) < 0 || gb_worker_decode(bytes, &header) < 0 ||
        header.type != GB_WORKER_STOP || header.epoch != epoch || header.sequence != 1 ||
        header.length || header.status)
        return 70;
    (void)close(3);
    return 0;
}
