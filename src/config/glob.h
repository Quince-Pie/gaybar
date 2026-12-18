#ifndef GAYBAR_CONFIG_GLOB_H
#define GAYBAR_CONFIG_GLOB_H
#include "protocol/value.h"

struct gb_globs;
struct gb_glob_workspace;
struct gb_glob_text {
    struct gb_bytes bytes;
};
enum gb_glob_kind : uint8_t { GB_GLOB_LITERAL, GB_GLOB_PATTERN, GB_GLOB_UNIVERSAL };
struct gb_glob_error {
    int error;
    uint32_t offset;
};
/* Whole-string, case-sensitive Unicode glob: *, ?, scalar ranges/classes,
 * [!...] / [^...] negation, and backslash escaping. No locale, path-separator
 * special case, extglob or POSIX named classes. Consecutive stars collapse.
 * Compilation is transactional: failure preserves all prior patterns and id.
 * budget is total tracked builder capacity, including any retained growth. */
[[nodiscard]] int gb_globs_add(struct gb_globs **set, struct gb_bytes pattern, size_t budget,
                               uint32_t *id, struct gb_glob_error *error);
void gb_globs_destroy(struct gb_globs **set);
size_t gb_globs_allocation(const struct gb_globs *set);
uint32_t gb_globs_count(const struct gb_globs *set);
[[nodiscard]] int gb_globs_kind(const struct gb_globs *set, uint32_t id, enum gb_glob_kind *kind);
/* Validates once for reuse across selectors. Borrows immutable UTF-8 bytes. */
[[nodiscard]] int gb_glob_text_prepare(struct gb_glob_text *text, struct gb_bytes bytes,
                                       struct gb_glob_error *error);
/* Sorted sparse NFA frontiers: O(input scalars * active states), linear worst
 * case in pattern states per scalar, no recursive/backtracking control flow.
 * Workspace capacity is reused across matches; budget covers its total storage.
 * Text/set must remain immutable during the call. Failure preserves *matches. */
[[nodiscard]] int gb_globs_match(const struct gb_globs *set, uint32_t id,
                                 const struct gb_glob_text *text,
                                 struct gb_glob_workspace **workspace, size_t budget,
                                 bool *matches);
void gb_glob_workspace_destroy(struct gb_glob_workspace **workspace);
size_t gb_glob_workspace_allocation(const struct gb_glob_workspace *workspace);
#endif
