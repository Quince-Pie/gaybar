#ifndef GAYBAR_SCENE_STYLE_READER_H
#define GAYBAR_SCENE_STYLE_READER_H
#include "cascade.h"
/* Prepared logical values retain both the use-site key/source and resolved
 * payload source. Child ranges name handles in this reader, not necessarily
 * GBC node IDs. The producer guarantees complete, acyclic container structure. */
struct gb_style_value {
    struct gb_config_value value;
    uint32_t usage, resolved;
    /* property() supplies the winning weak-to-strong layer ordinal. Nested
     * get() values have no independent declaration precedence. */
    uint32_t precedence;
};
struct gb_style_reader {
    struct gb_declarations *declarations;
    const void *context;
    uint32_t properties;
    int (*property)(const void *context, uint32_t ordinal, struct gb_style_value *value,
                    struct gb_style_error *error);
    int (*get)(const void *context, uint32_t handle, struct gb_style_value *value,
               struct gb_style_error *error);
};
#endif
