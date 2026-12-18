#ifndef GAYBAR_ARTIFACT_CACHE_H
#define GAYBAR_ARTIFACT_CACHE_H

#include "artifact.h"

/* These potentially blocking filesystem operations belong to the supervised
 * compiler/maintenance process. The directory is a private, same-UID cache.
 * Native code with that UID is trusted; checksums are not signatures. */
[[nodiscard]] int gb_cache_check_directory(int directory);
/* Returns 1 on a verified, sealed hit, 0 on a miss, or a negative error. On a
 * failed restore the destination is truncated back to empty unless that cleanup
 * itself fails. Caller can discard it and compile into a fresh memfd. */
[[nodiscard]] int gb_cache_restore(int directory, const struct gb_artifact_identity *identity,
                                   int destination);
/* Publishes a sealed artifact atomically; readers see a complete old/new entry.
 * File and directory are synced before success. A failure after publication means
 * visibility may have changed but durability was not confirmed. */
[[nodiscard]] int gb_cache_publish(int directory, const struct gb_artifact_identity *identity,
                                   int artifact);
/* Removes only abandoned temporary publications, leaving active publishers and
 * unrelated entries alone. Run in a maintenance turn, not on every cache hit. */
[[nodiscard]] int gb_cache_recover(int directory, uint64_t *removed);
enum : uint64_t { GB_CACHE_DEFAULT_MAX_BYTES = UINT64_C(256) << 20 };
/* Evicts oldest published artifacts by mtime until retained artifact bytes fit
 * max_bytes. preserve keeps a newly published identity resident even if its own
 * size exceeds max_bytes. Active/abandoned temporaries and unrelated files are
 * untouched. Concurrent create-only publications may proceed during the initial
 * size scan. Over-quota sorting and removal exclude namespace changes. Removal
 * byte counts saturate at UINT64_MAX when eligible sparse files exceed it. */
[[nodiscard]] int gb_cache_evict(int directory, uint64_t max_bytes,
                                 const struct gb_artifact_identity *preserve,
                                 uint64_t *removed_files, uint64_t *removed_bytes);

#endif
