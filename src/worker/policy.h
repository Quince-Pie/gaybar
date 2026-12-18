#ifndef GAYBAR_WORKER_POLICY_H
#define GAYBAR_WORKER_POLICY_H

#include "runtime.h"

enum : uint32_t { GB_WASM_MAX_PAGES = 65536u };

/* Context-independent facts established before compilation/instantiation and
 * retained in a trusted compiled artifact. No live module pointer is exported. */
struct gb_wasm_requirements {
    uint32_t initial_pages, maximum_pages, capabilities;
};

[[nodiscard]] int gb_wasm_memory_requirements(const void *source, size_t length,
                                              struct gb_wasm_requirements *requirements);
/* code is WAMR's opaque loaded module, validated by its binary loader. */
[[nodiscard]] int gb_wasm_import_requirements(void *code,
                                              struct gb_wasm_requirements *requirements);
[[nodiscard]] int gb_wasm_check_limits(const struct gb_wasm_requirements *requirements,
                                       const struct gb_wasm_limits *limits);

#endif
