#ifndef GAYBAR_COMPILER_CODEGEN_H
#define GAYBAR_COMPILER_CODEGEN_H

#include "worker/policy.h"

typedef int (*gb_codegen_sink)(void *context, const struct gb_wasm_requirements *requirements,
                               const uint8_t *code, uint32_t length);
[[gnu::visibility("hidden")]] extern const char gb_compiler_adapter_id[];
struct gb_codegen_api {
    uint32_t version, size;
    const char *identity;
    int (*compile)(uint8_t *source, uint32_t length, const struct gb_wasm_limits *limits, char *cpu,
                   char *features, gb_codegen_sink emit, void *emit_context, uint32_t *code_length,
                   struct gb_wasm_error *error);
};
/* Deliberately versioned data symbol; no function is called before the frontend
 * verifies this ABI and the complete adapter build identity. */
extern const struct gb_codegen_api gb_codegen_api_v1;

#endif
