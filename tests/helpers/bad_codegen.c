#include "compiler/codegen.h"

#include <unistd.h>

static int forbidden(uint8_t *source, uint32_t length, const struct gb_wasm_limits *limits,
                     char *cpu, char *features, gb_codegen_sink emit, void *context,
                     uint32_t *code_length, struct gb_wasm_error *error)
{
    (void)source;
    (void)length;
    (void)limits;
    (void)cpu;
    (void)features;
    (void)emit;
    (void)context;
    (void)code_length;
    (void)error;
    _exit(99); /* A matching ABI is insufficient authority to call this backend. */
}

const struct gb_codegen_api gb_codegen_api_v1 = {.version = 1,
                                                 .size = sizeof(struct gb_codegen_api),
                                                 .identity = "wrong adapter build",
                                                 .compile = forbidden};
