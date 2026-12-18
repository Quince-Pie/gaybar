#ifndef GAYBAR_COMPILER_OPTIONS_H
#define GAYBAR_COMPILER_OPTIONS_H
#include <stdint.h>

enum : uint32_t {
    SW_BOUNDS = 1u << 0,
    STACK_BOUNDS = 1u << 1,
    AUX_BOUNDS = 1u << 2,
    BULK = 1u << 3,
    BULK_OPT = 1u << 4,
    REFERENCES = 1u << 5,
    LONG_INDIRECT = 1u << 6
};
static constexpr uint32_t compile_flags =
    SW_BOUNDS | STACK_BOUNDS | AUX_BOUNDS | BULK | BULK_OPT | REFERENCES | LONG_INDIRECT;
static constexpr uint32_t optimization_level = 3;
static constexpr uint32_t code_model = 3;
#endif
