#ifndef GAYBAR_SCENE_CASCADE_H
#define GAYBAR_SCENE_CASCADE_H
#include "config/schema.h"
struct gb_style_cascade;
struct gb_style_layer {
    uint32_t table;
    /* Ancestor variable scopes can participate without reapplying their
     * properties; inherited properties are already computed values. */
    bool tokens_only;
};
struct gb_style_error {
    int error;
    uint32_t usage, value;
};
/* One element's complete weak-to-strong declaration list. Properties and typed
 * token bindings are flattened independently. The result retains declarations,
 * including their documented borrowed-input requirement when not mapped.
 * No recursion, per-entry allocation, or dependency-depth limit. Reference
 * ownership and lazy alias resolution belong to one native owner thread. */
[[nodiscard]] int gb_style_cascade_create(struct gb_style_cascade **out,
                                          struct gb_declarations *declarations,
                                          const struct gb_style_layer *layers, uint32_t count,
                                          size_t budget, struct gb_style_error *error);
void gb_style_cascade_acquire(struct gb_style_cascade *cascade);
void gb_style_cascade_release(struct gb_style_cascade *cascade);
size_t gb_style_cascade_allocation(const struct gb_style_cascade *cascade);
uint32_t gb_style_cascade_count(const struct gb_style_cascade *cascade);
/* Prepared winning property, its owning style table and original key. */
[[nodiscard]] int gb_style_cascade_at(const struct gb_style_cascade *cascade, uint32_t index,
                                      uint32_t *source, uint32_t *table, struct gb_bytes *name);
/* Winning weak-to-strong layer ordinal, retained for domain shorthand expansion. */
[[nodiscard]] int gb_style_cascade_rank(const struct gb_style_cascade *cascade, uint32_t index,
                                        uint32_t *rank);
[[nodiscard]] int gb_style_cascade_find(const struct gb_style_cascade *cascade,
                                        struct gb_bytes name, uint32_t *source);
/* Whole-value ${name} references preserve the selected GBC type. $${name}
 * escapes one leading dollar. Alias cycles/missing bindings fail with both use
 * and value source IDs. Unused bindings need not resolve in this context. */
[[nodiscard]] int gb_style_cascade_resolve(const struct gb_style_cascade *cascade, uint32_t source,
                                           struct gb_config_value *value, uint32_t *resolved,
                                           struct gb_style_error *error);
const struct gb_config *gb_style_cascade_input(const struct gb_style_cascade *cascade);
/* Borrowed owner for native preparation adapters; acquire before retaining. */
struct gb_declarations *gb_style_cascade_declarations(const struct gb_style_cascade *cascade);
uint32_t gb_style_cascade_tokens(const struct gb_style_cascade *cascade);
[[nodiscard]] int gb_style_cascade_token(const struct gb_style_cascade *cascade, uint32_t ordinal,
                                         struct gb_bytes *name, uint32_t *source);
#endif
