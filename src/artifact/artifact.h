#ifndef GAYBAR_ARTIFACT_ARTIFACT_H
#define GAYBAR_ARTIFACT_ARTIFACT_H

#include "worker/policy.h"

enum : uint32_t { GB_ARTIFACT_HEADER = 160, GB_ARTIFACT_HASH = 32, GB_ARTIFACT_PROFILE = 32 };

struct gb_artifact_identity {
    uint8_t runtime[GB_ARTIFACT_HASH], source[GB_ARTIFACT_HASH], key[GB_ARTIFACT_HASH];
};
struct gb_artifact_view {
    struct gb_wasm_requirements requirements;
    struct gb_artifact_identity identity;
    const uint8_t *policy, *code;
    uint32_t policy_length, code_length;
    const uint8_t *cpus; /* Sorted unique little-endian u32 IDs certified by producer. */
    uint32_t cpu_count;
};
struct gb_artifact_mapping {
    void *address;
    size_t length;
    struct gb_artifact_view view;
};
struct gb_artifact_span {
    const void *bytes;
    size_t length;
};

[[nodiscard]] int gb_artifact_hash(const struct gb_artifact_span *spans, size_t count,
                                   uint8_t out[GB_ARTIFACT_HASH]);
[[nodiscard]] int gb_artifact_identity(const char *runtime_id, const void *source,
                                       uint32_t source_length, const void *policy,
                                       uint32_t policy_length,
                                       struct gb_artifact_identity *identity);
void gb_artifact_name(const uint8_t key[GB_ARTIFACT_HASH], char name[69]);

/* The native compiler/cache service is the sole producer. Destination must be
 * an empty sealable memfd. A successful return makes its bytes immutable. */
[[nodiscard]] int gb_artifact_write(int destination, const struct gb_artifact_identity *identity,
                                    const struct gb_wasm_requirements *requirements,
                                    const void *policy, uint32_t policy_length, const void *code,
                                    uint32_t code_length);
/* Full integrity/format verification of a privately owned snapshot. Hashes
 * detect corruption; they do not authenticate attacker-supplied native code. */
[[nodiscard]] int gb_artifact_verify(const void *bytes, size_t length,
                                     const struct gb_artifact_identity *expected,
                                     struct gb_artifact_view *view);
/* Only for a descriptor issued by the trusted compiler service. Verifies seals,
 * header structure and runtime identity, then exposes its prepared facts. It
 * does not redundantly hash data already verified and sealed by that producer. */
[[nodiscard]] int gb_artifact_map_trusted(int fd, const uint8_t runtime[GB_ARTIFACT_HASH],
                                          struct gb_artifact_mapping *mapping);
void gb_artifact_unmap(struct gb_artifact_mapping *mapping);
[[nodiscard]] int gb_artifact_seal(int fd);

#endif
